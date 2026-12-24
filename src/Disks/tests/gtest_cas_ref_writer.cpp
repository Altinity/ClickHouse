#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasNamespaceJanitor.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasOrphanManifestSweep.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefProtocol.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefLogFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCkptFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefSnapshotFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Parts/PartFolderAccess.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Storages/MergeTree/checkDataPart.h>
#include <Disks/tests/cas_killable_query.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <base/scope_guard.h>

#include <Poco/Exception.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

/// Task 10: the writer's ref persistence on the snapshot+log protocol. Covers the plan's Task 10
/// failing-test list: empty+birth recovery; snapshot+tail recovery; recovery restart on a vanished
/// object (converging on a newer snapshot); the append lane's wedge semantics (blocks the same table,
/// leaves other tables free, applies a later-observed-durable append before unwedging); invalid batch
/// entries failing in isolation; and the S3 request-cost contract (one create for a warm isolated
/// mutation, one create shared by a compatible batch).

namespace DB::ErrorCodes
{
extern const int ABORTED;
extern const int CAS_OWNERSHIP_CONFLICT;
extern const int FILE_DOESNT_EXIST;
extern const int CORRUPTED_DATA;
extern const int INVALID_STATE;
extern const int LOGICAL_ERROR;
extern const int NETWORK_ERROR;
extern const int QUERY_WAS_CANCELLED;
extern const int READONLY;
extern const int S3_ERROR;
extern const int TIMEOUT_EXCEEDED;
}

namespace ProfileEvents
{
extern const Event CASRefSnapshotPutBytes;
extern const Event CASRefSnapshotPublishDispatched;
extern const Event CASRefCheckpointNotAdvanced;
extern const Event CASRetryLater;
extern const Event CASRefRecoveryEpochSealed;
extern const Event CASRefRecoveryRetries;
extern const Event CASGCStuckRemovals;
extern const Event CASAdmissionRefusedReads;
extern const Event CASAdmissionRefusedWrites;
}

using namespace DB::Cas;
using DB::Cas::tests::CountingBackend;
using DB::Cas::tests::exceptionCodeOf;
using DB::Cas::tests::onKillableQueryThread;
using DB::Cas::tests::StoppedBy;
using DB::Cas::tests::committedRow;
using DB::Cas::tests::expectThrowsCode;
using DB::Cas::tests::expectThrowsCodeWithMessage;
using DB::Cas::tests::minimalLiveSnapshot;
using DB::Cas::tests::namespaceBirthOp;
using DB::Cas::tests::publishCommittedOps;
using DB::Cas::tests::runRegularRoundReclaiming;
using DB::Cas::tests::writeRefSnapshotRaw;
using DB::Cas::tests::writeSealAt;

namespace
{

/// The budget every wedge fixture here uses. It bounds the mount lease's own admission arithmetic and
/// nothing else: a write's ATTEMPT COUNT is the `Retry` policy's, and the ref lane's is `standard`, so
/// no budget field can make an injected fault conclusive. What does is `driveToTheWedge` below --
/// the fault stays armed for the whole call while the injected clock carries it to its own deadline.
CasRequestBudget wedgeTestBudget()
{
    CasRequestBudget budget;
    budget.attempt_timeout_ms = 100;
    budget.lease_safety_margin_ms = 100;
    return budget;
}

/// The engine reissues an unresolved write until its OWN retry window closes, and that window is
/// measured on a clock the engine reads. Both seams here share one counter -- the sleep the engine
/// performs is what advances the clock -- so a fault that stays armed ends the call at its deadline
/// with no real time passing. Installed on the whole pool, because the ref-lane write, its settling
/// read and the recovery retry loop all pace through the same seam. The pool owns the closures and the
/// closures own the clock, so it outlives everything that can still read it.
class VirtualRetryClock
{
public:
    static std::shared_ptr<VirtualRetryClock> installOn(const PoolPtr & store)
    {
        auto clock = std::make_shared<VirtualRetryClock>();
        store->setCasRequestNowFnForTest([clock] { return clock->nowMs(); });
        store->setCasRetrySleepForTest([clock](uint64_t ms) { clock->advance(ms); });
        return clock;
    }

    uint64_t nowMs() const
    {
        std::lock_guard lock(mutex);
        return now_ms;
    }
    size_t pauseCount() const
    {
        std::lock_guard lock(mutex);
        return pauses;
    }
    uint64_t longestPause() const
    {
        std::lock_guard lock(mutex);
        return longest_pause;
    }

    void advance(uint64_t ms)
    {
        std::lock_guard lock(mutex);
        /// Plus one millisecond, because full jitter can draw a ZERO pause: a clock that does not move
        /// would leave the loop reissuing for ever against a fault that never clears.
        now_ms += ms + 1;
        ++pauses;
        longest_pause = std::max(longest_pause, ms);
    }

private:
    mutable std::mutex mutex;
    uint64_t now_ms = 0;
    size_t pauses = 0;
    uint64_t longest_pause = 0;
};

/// A `CasEvent` sink safe to hand to `Pool::setEventSink`: the emit runs on whatever thread the pool's
/// background syncer happens to be on, and the test reads the accumulated events afterward from the
/// main test thread with no other ordering between the two -- a bare `std::vector` there is a real data
/// race (the class this file's four `setEventSink` call sites all had, hidden because a debug/ASan build
/// doesn't reliably catch an unsynchronized push_back/iterator-read pair on a small vector), and even a
/// mutex-guarded one declared as a plain local is not enough on its own: a background publish can hold
/// an extra `shared_from_this()` past this frame's return, so the log itself must be heap-owned too.
/// `DB::Cas::tests::SharedEventLog` is exactly this shape (push under lock, snapshot copies out under
/// lock so a caller iterating the result never holds the mutex across a callback into the pool).
using DB::Cas::tests::SharedEventLog;

template <typename BackendT>
PoolPtr openPool(const std::shared_ptr<BackendT> & backend, CasRequestBudget budget = {})
{
    /// Recovery tests seed ref-log/snapshot residue before opening; a pool with such residue always has a
    /// `_pool_meta` in production, so establish it first (Task 7's zero-write bootstrap check refuses to
    /// mint a fresh identity over residual data — see `seedPoolMetaForRestart`). Idempotent, and a no-op
    /// for the fresh-open tests that seed nothing (the subsequent open validates the just-created meta).
    DB::Cas::tests::seedPoolMetaForRestart(*backend);
    /// What the request engine reserves per attempt is the BACKEND's attempt timeout, not the budget
    /// field alone; pair the two so the mount lease's admission arithmetic sees what the budget claims.
    backend->setAttemptTimeoutMs(budget.attempt_timeout_ms);
    return Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .cas_request_budget = budget});
}

/// Task 11: like `openPool`, but the caller supplies (and owns) the rest of the config -- snapshot
/// thresholds, grace age, a fake `boot_ms_fn`, etc. `pool_prefix`/`server_root_id` are pinned so every
/// test in this file addresses the same pool shape.
template <typename BackendT>
PoolPtr openPoolWithConfig(const std::shared_ptr<BackendT> & backend, PoolConfig config)
{
    config.pool_prefix = "p";
    config.server_root_id = "test";
    DB::Cas::tests::seedPoolMetaForRestart(*backend);   /// see `openPool` above
    /// What the request engine reserves per attempt is the BACKEND's attempt timeout, not the budget
    /// field alone; pair the two so the mount lease's admission arithmetic sees what the budget claims.
    backend->setAttemptTimeoutMs(config.cas_request_budget.attempt_timeout_ms);
    return Pool::open(backend, std::move(config));
}

/// Mirrors gtest_cas_part_write.cpp's startBuildFor/publishOneBlobPart, minus the blob (an empty-entry
/// manifest is a legal, blob-free part -- the ref-writer tests only care about ref/manifest identity).
///
/// Stage B (Task 4-C): pin `ns` to the sentinel before the first real touch -- ONE choke point for
/// every test in this file, since every real-path setup here funnels through `startBuildFor` (directly,
/// or via `publishEmptyPart` below). Many of this file's tests separately compute an expected key via
/// `DB::Cas::tests::fixture::fixtureLife(ns)` for fault injection/verification; without this the real
/// production birth mints a random incarnation and those computed keys land nowhere real.
PartWriteTxnPtr startBuildFor(const PoolPtr & s, const RootNamespace & ns, const String & ref)
{
    DB::Cas::tests::casAdmitRecoverableEntry(*s->poolBackendPtr(), s->layout(), ns, s->liveWriterEpoch());
    PartWriteInfo info;
    info.intended_namespace = ns;
    info.intended_ref = ns.string() + "/" + ref;
    return s->beginPartWrite(info);
}

ManifestId publishEmptyPart(const PoolPtr & s, const RootNamespace & ns, const String & ref)
{
    auto build = startBuildFor(s, ns, ref);
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, ref, id);
    build->promote(ns, ref, build->buildId(), id);
    return id;
}

void publishWithProductionBirth(const PoolPtr & store, const RootNamespace & ns, const String & ref)
{
    PartWriteInfo info;
    info.intended_namespace = ns;
    info.intended_ref = ns.string() + "/" + ref;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, ref, id);
    build->promote(ns, ref, build->buildId(), id);
}

/// Fixture observations of durable state run on an OPEN fence: they are not writes a mount admitted,
/// and each owns the `CasRequests` its operation borrows, so none of these hands one back.
std::optional<CkptSample> readCkptForTest(const BackendPtr & backend, const Layout & layout,
                                          const NamespaceLifeId & life)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    return readCkpt(op, layout, life);
}

CasRefCatalog::Snapshot readCatalogForTest(const BackendPtr & backend, const Layout & layout)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    return CasRefCatalog::read(op, layout);
}

/// A fixture's own conditional replace, for the races these tests stage by hand.
bool replaceForTest(const BackendPtr & backend, const String & key, const String & bytes,
                    const Etag & expected)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    return std::holds_alternative<Committed>(op.replace(key, bytes, expected, Retry::standard()));
}

void casAdmitEntryForTest(const BackendPtr & backend, const Layout & layout, uint64_t gc_shards,
                          const CatalogEntry & entry)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    CasRefCatalog::casAdmitEntry(op, layout, gc_shards, entry);
}

std::optional<NamespaceLifeId> lifeIfCatalogedForTest(const BackendPtr & backend, const Layout & layout,
                                                      const RootNamespace & ns)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    return CasRefCatalog::lifeIfCataloged(op, layout, ns);
}

uint64_t allocateWriterEpochForTest(const BackendPtr & backend, const Layout & layout, const String & server_root_id)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    return allocateWriterEpoch(op, layout, server_root_id, [] { return RefCatalog{}; });
}

/// A fixture enumeration on an open fence: the primitive `list` override in this file's test backend
/// hides the legacy name, and a test walking a prefix should ride the same engine production does.
ListPage listForTest(const BackendPtr & backend, const String & prefix, const String & cursor, size_t limit)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    return op.list(prefix, cursor, limit, Retry::standard());
}

/// The same open-fence idiom as `listForTest` above, for the raw observations this file's fixtures make
/// directly against a `RefWriterTestBackend` outside any Pool operation.
std::optional<DB::Cas::Object> readOf(const BackendPtr & backend, const String & key)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    return op.read(key, Retry::standard());
}

bool createRaw(const BackendPtr & backend, const String & key, const String & bytes)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    return std::holds_alternative<Committed>(op.create(key, bytes, Retry::standard()));
}

CatalogEntry catalogEntryOrThrow(const BackendPtr & backend, const Layout & layout, const RootNamespace & ns)
{
    const RefCatalog catalog = readCatalogForTest(backend, layout).catalog;
    const auto it = std::find_if(catalog.entries.begin(), catalog.entries.end(), [&](const CatalogEntry & entry)
    {
        return entry.ns == ns;
    });
    if (it == catalog.entries.end())
        throw std::runtime_error("catalog entry missing from test fixture");
    return *it;
}

CatalogEntry replaceCatalogLifeForRuntimeRace(
    const BackendPtr & backend, const Layout & layout, const CatalogEntry & predecessor,
    UInt128 successor_incarnation)
{
    const CasRefCatalog::Snapshot before_delete = readCatalogForTest(backend, layout);
    RefCatalog without_predecessor = before_delete.catalog;
    std::erase_if(without_predecessor.entries, [&](const CatalogEntry & entry)
    {
        return entry.ns == predecessor.ns && entry.incarnation == predecessor.incarnation;
    });
    if (!before_delete.etag
        || !replaceForTest(backend, layout.refCatalogKey(), encodeRefCatalog(without_predecessor),
                           *before_delete.etag))
        throw std::runtime_error("test failed to retire exact predecessor catalog life");

    CatalogEntry successor{
        .ns = predecessor.ns,
        .state = NsState::Live,
        .incarnation = successor_incarnation,
        .creator = std::nullopt};
    const CasRefCatalog::Snapshot after_delete = readCatalogForTest(backend, layout);
    RefCatalog reborn = after_delete.catalog;
    reborn.entries.push_back(successor);
    if (!after_delete.etag
        || !replaceForTest(backend, layout.refCatalogKey(), encodeRefCatalog(reborn), *after_delete.etag))
        throw std::runtime_error("test failed to publish successor catalog life");
    return successor;
}

std::optional<RefTxnId> listGreatestLogIdForTest(
    Backend & backend, const Layout & layout, const RootNamespace & ns);

std::optional<RefTxnId> listGreatestLogIdForLifeForTest(
    Backend & backend, const Layout & layout, const NamespaceLifeId & life)
{
    DB::Cas::tests::OperationForTest op(backend);
    std::optional<RefTxnId> greatest;
    String cursor;
    for (;;)
    {
        const ListPage page = (*op).list(layout.namespaceStreamPrefix(life), cursor, 1000, Retry::standard());
        for (const ListedKey & listed : page.keys)
        {
            const auto parsed = layout.parseRefObjectKey(listed.key);
            if (parsed && parsed->life_id == life.incarnation && parsed->kind == RefObjectKind::Log
                && (!greatest || *greatest < parsed->txn_id))
                greatest = parsed->txn_id;
        }
        if (page.next_cursor.empty())
            return greatest;
        cursor = page.next_cursor;
    }
}

struct CompletedRemovingFixture
{
    CatalogEntry predecessor;
    uint64_t writer_epoch = 0;
    uint64_t runtime_identity = 0;
};

CompletedRemovingFixture prepareResidentRemovalForDrain(
    const PoolPtr & store, const BackendPtr & backend, const RootNamespace & ns, Gc & gc)
{
    publishWithProductionBirth(store, ns, "predecessor");
    const CatalogEntry predecessor = catalogEntryOrThrow(backend, store->layout(), ns);
    const uint64_t writer_epoch = store->liveWriterEpoch();
    const uint64_t runtime_identity = store->refTableRuntimeIdentityForTest(ns);

    if (runRegularRoundReclaiming(gc).deferred)
        throw std::runtime_error("fixture publish unexpectedly deferred");
    store->dropNamespace(ns);
    const CatalogEntry removing = catalogEntryOrThrow(backend, store->layout(), ns);
    if (removing.state != NsState::Removing || removing.incarnation != predecessor.incarnation)
        throw std::runtime_error("fixture removal did not publish the expected exact Removing row");
    if (runRegularRoundReclaiming(gc).deferred)
        throw std::runtime_error("fixture terminal fold unexpectedly deferred");

    DB::Cas::tests::OperationForTest drain_op(backend);
    const GcState state = decodeGcState((*drain_op).read(store->layout().gcStateKey(), Retry::standard())->bytes);
    const CasFoldSeal seal = decodeFoldSeal(
        (*drain_op).read(store->layout().foldSealKey(state.snap_generation, state.snap_attempt), Retry::standard())->bytes);
    const auto row = seal.ref_lives.find(predecessor.incarnation);
    if (row == seal.ref_lives.end() || !row->second.cleanup_evidence)
        throw std::runtime_error("fixture terminal fold produced no cleanup evidence");
    return {predecessor, writer_epoch, runtime_identity};
}

ManifestRef manifestRef(uint64_t epoch, uint64_t seq, uint32_t ordinal)
{
    return ManifestRef{epoch, seq, ordinal};
}

/// Task 11: an INDEPENDENT ground truth for "cache-replay equivalence" tests -- lists every `_log/`
/// key under `ns` directly off the backend (ignoring any snapshot), decodes and replays them in id
/// order via the SAME shared state machine the writer uses, and returns the resulting state. A
/// published snapshot's bytes must equal `encodeRefTableSnapshot(snapshotOf(replay-through-X, ns))`
/// for this oracle's replay truncated at `X`.
RefTableState independentFullReplayForTest(Backend & backend, const Layout & layout, const RootNamespace & ns,
                                            std::optional<RefTxnId> up_to = std::nullopt)
{
    DB::Cas::tests::OperationForTest op(backend);
    std::vector<RefTxnId> ids;
    String cursor;
    for (;;)
    {
        const ListPage page = (*op).list(layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)), cursor, 1000, Retry::standard());
        for (const ListedKey & lk : page.keys)
        {
            const auto parsed = layout.parseRefObjectKey(lk.key);
            if (parsed && parsed->life_id == DB::Cas::tests::fixture::fixtureLife(ns).incarnation && parsed->kind == RefObjectKind::Log
                && (!up_to || !(*up_to < parsed->txn_id)))
                ids.push_back(parsed->txn_id);
        }
        if (page.next_cursor.empty())
            break;
        cursor = page.next_cursor;
    }
    std::sort(ids.begin(), ids.end());

    RefTableState state;
    for (const RefTxnId & id : ids)
    {
        const auto got = (*op).read(layout.refLogKey(DB::Cas::tests::fixture::fixtureLife(ns), id), Retry::standard());
        applyRefLogTxn(state, decodeRefLogTxn(openObject(FormatId::RefLog, got->bytes), ns.string(), id));
    }
    return state;
}

/// The greatest `_snap/<id>.proto` key currently present for `ns`, found via a fresh LIST (independent
/// of the Pool's own cached bookkeeping).
std::optional<RefTxnId> listGreatestSnapshotIdForTest(Backend & backend, const Layout & layout, const RootNamespace & ns)
{
    DB::Cas::tests::OperationForTest op(backend);
    std::optional<RefTxnId> greatest;
    String cursor;
    for (;;)
    {
        const ListPage page = (*op).list(layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)), cursor, 1000, Retry::standard());
        for (const ListedKey & lk : page.keys)
        {
            const auto parsed = layout.parseRefObjectKey(lk.key);
            if (parsed && parsed->life_id == DB::Cas::tests::fixture::fixtureLife(ns).incarnation && parsed->kind == RefObjectKind::Snap
                && (!greatest || *greatest < parsed->txn_id))
                greatest = parsed->txn_id;
        }
        if (page.next_cursor.empty())
            break;
        cursor = page.next_cursor;
    }
    return greatest;
}

/// A backend that can (a) force one `get()` on a chosen exact key to return absent exactly once
/// (simulating an object vanishing after recovery sampled its exact checkpoint, with an optional side effect
/// fired at that exact moment -- e.g. publishing a covering newer snapshot, mirroring a concurrent GC
/// cleanup+republish race), and (b) force a create-shaped write on keys matching a chosen substring to throw an
/// ambiguous (Unresolved-classified) exception a bounded number of times, optionally still capturing
/// the (key, bytes) so a test can later "deliver" it -- simulating a request whose RESPONSE was lost
/// even though the write eventually landed server-side.
class RefWriterTestBackend : public CountingBackend
{
public:
    RefWriterTestBackend()
    {
        DB::Cas::tests::seedPoolMetaForRestart(*this);
    }

    void clearRequestJournal()
    {
        std::lock_guard lock(request_journal_mutex);
        request_journal.clear();
    }

    void recordRequestJournalEvent(String event)
    {
        std::lock_guard lock(request_journal_mutex);
        request_journal.push_back(std::move(event));
    }

    std::vector<String> requestJournal() const
    {
        std::lock_guard lock(request_journal_mutex);
        return request_journal;
    }

    std::set<String> vanish_once_keys;
    std::function<void()> on_vanish_fire;

    enum class CatalogCasFault : uint8_t
    {
        None,
        CommitThenThrow,
        OtherWriterReplacement,
        /// Every matching catalog CAS throws an ambiguous error without landing, until reset to `None`.
        ThrowUncommitted,
        /// The first matching catalog CAS is kept instead of applied and its response is lost. Later ones
        /// throw as in `ThrowUncommitted`. `releaseHeldCatalogWrite` applies the kept write.
        HoldUncommitted,
    };
    CatalogCasFault catalog_cas_fault = CatalogCasFault::None;
    String catalog_fault_key;
    String catalog_replacement_bytes;
    int catalog_resolution_get_fault_count = 0;
    bool catalog_cas_fault_fired = false;
    /// Fail one selected catalog GET after allowing an exact number of earlier catalog GETs through.
    /// This reaches the removal lane's post-close observation without faulting its initial discovery.
    int catalog_gets_before_fault = -1;
    int catalog_get_fault_count = 0;
    /// Fail `get_fault_count` GETs of the exact key `get_fault_key`.
    String get_fault_key;
    int get_fault_count = 0;
    /// Called with the key at the start of every GET, before any fault. May re-enter the pool.
    std::function<void(const String &)> read_observer;

    String fault_key_substr;
    int fault_count = 0;
    /// LATCHED: a COUNT can no longer make an injected fault conclusive, because the write engine
    /// settles each ambiguity by an exact read and then REISSUES -- a fault that runs out mid-call is
    /// answered by the next attempt instead of by the call's own deadline, which is the difference
    /// between a wedge and a commit. While this is set the count is topped up before every matching
    /// create, so the fault outlasts the whole call.
    bool fault_latched = false;
    bool ckpt_conflict_latched = false;
    /// Let the first `fault_skip` matching PUTs through untouched before `fault_count` starts faulting.
    /// Needed now that recovery's in-band epoch seal (INV-2) shares the `_log/` prefix with every other
    /// write under a namespace: a test that wants to fault something LATER in the same prefix (e.g. the
    /// stale-precommit sweep's removal chunk) must skip past recovery's own seal writes first. Same
    /// seam as `ChunkFaultBackend::fault_skip` in `cas_test_helpers.h`.
    int fault_skip = 0;
    std::optional<std::pair<String, String>> pending_delayed_write;

    /// (I1) On a matching create-shaped write, a FOREIGN writer lands a DIFFERENT object at the exact key and
    /// then this attempt's response is lost -- so the controller's resolve-before-reissue GET observes
    /// different bytes and must raise CORRUPTED_DATA (a proven conflict, never a retry signal).
    /// By default the foreign object is the attempt's own bytes plus a trailing marker -- UNDECODABLE
    /// for zstd-framed objects (the frame size no longer matches), which is exactly right for tests
    /// that pin fail-closed handling of a corrupt object. Tests that instead need a VALID foreign
    /// object (e.g. a real cross-process seal to be adopted on retry) set `corrupt_foreign_bytes`.
    String corrupt_key_substr;
    int corrupt_count = 0;
    String corrupt_foreign_bytes;

    String ckpt_conflict_key;
    size_t ckpt_conflict_count = 0;
    String ckpt_get_hook_key;
    std::function<void()> ckpt_get_hook;

    /// Force a stream `LIST` to throw a transient object-store error (S3_ERROR) a bounded number of
    /// times. Recovery must not consume this injection; callers that intentionally enumerate still do.
    int list_fault_count = 0;

    DB::Cas::Backend::RawListPage list(const String & prefix, const String & cursor, size_t limit,
                                       DB::Cas::TransportAccess & access) override
    {
        if (list_fault_count > 0)
        {
            --list_fault_count;
            throw DB::Exception(DB::ErrorCodes::S3_ERROR, "RefWriterTestBackend: simulated transient LIST failure");
        }
        return CountingBackend::list(prefix, cursor, limit, access);
    }

    std::optional<DB::Cas::Backend::Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        recordRequestJournalEvent("GET " + key);
        if (read_observer)
            read_observer(key);
        if (key == get_fault_key && get_fault_count > 0)
        {
            --get_fault_count;
            throw std::runtime_error("RefWriterTestBackend: simulated read failure");
        }
        if (key == ckpt_get_hook_key && ckpt_get_hook)
        {
            auto hook = std::exchange(ckpt_get_hook, nullptr);
            hook();
        }
        if (key == catalog_fault_key && catalog_get_fault_count > 0 && catalog_gets_before_fault >= 0)
        {
            if (catalog_gets_before_fault == 0)
            {
                --catalog_get_fault_count;
                throw std::runtime_error("RefWriterTestBackend: simulated catalog admission read failure");
            }
            --catalog_gets_before_fault;
        }
        if (catalog_cas_fault_fired && key == catalog_fault_key && catalog_resolution_get_fault_count > 0)
        {
            --catalog_resolution_get_fault_count;
            throw std::runtime_error("RefWriterTestBackend: simulated catalog resolution read failure");
        }
        const auto it = vanish_once_keys.find(key);
        if (it != vanish_once_keys.end())
        {
            vanish_once_keys.erase(it);
            if (on_vanish_fire)
            {
                auto fire = std::move(on_vanish_fire);
                on_vanish_fire = nullptr;
                fire();
            }
            return std::nullopt;
        }
        return CountingBackend::read(key, access);
    }

    /// Every write fault hangs off the ONE keyed primitive. Which of them applies is decided by whether
    /// the write carries a precondition, which is exactly what used to separate a conditional replace
    /// from a create.
    std::expected<String, DB::Cas::Backend::RawConflict> write(
        const String & key, const String & bytes, const std::optional<String> & expected_value,
        DB::Cas::TransportAccess & access) override
    {
        topUpLatchedFaults(key, expected_value);
        if (expected_value)
            return conditionalReplaceForTest(key, bytes, *expected_value, access);
        return createForTest(key, bytes, access);
    }

    /// Both latches are re-armed HERE rather than inside each seam, so a latched fault reads exactly
    /// like the counted one it replaces.
    void topUpLatchedFaults(const String & key, const std::optional<String> & expected_value)
    {
        if (ckpt_conflict_latched && key == ckpt_conflict_key)
            ckpt_conflict_count = 1;
        if (fault_latched && !expected_value && fault_skip == 0 && !fault_key_substr.empty()
            && key.find(fault_key_substr) != String::npos)
            fault_count = 1;
    }

    void disarmFaults()
    {
        fault_latched = false;
        ckpt_conflict_latched = false;
        fault_count = 0;
        fault_skip = 0;
        ckpt_conflict_count = 0;
        corrupt_count = 0;
    }

    std::expected<String, DB::Cas::Backend::RawConflict> conditionalReplaceForTest(
        const String & key, const String & bytes, const String & expected_value,
        DB::Cas::TransportAccess & access)
    {
        recordRequestJournalEvent("CAS " + key);
        if (key == ckpt_conflict_key && ckpt_conflict_count > 0)
        {
            --ckpt_conflict_count;
            return std::unexpected(DB::Cas::Backend::RawConflict{});
        }
        if (key == catalog_fault_key && catalog_cas_fault == CatalogCasFault::HoldUncommitted && !held_catalog_write)
        {
            catalog_cas_fault_fired = true;
            const auto current = InMemoryBackend::read(key, access);
            held_catalog_write = HeldWrite{key, bytes, current ? current->bytes : String{}};
            throw Poco::TimeoutException("RefWriterTestBackend: catalog CAS response lost; the request is still in flight");
        }
        if (key == catalog_fault_key
            && (catalog_cas_fault == CatalogCasFault::ThrowUncommitted || catalog_cas_fault == CatalogCasFault::HoldUncommitted))
        {
            catalog_cas_fault_fired = true;
            throw Poco::TimeoutException("RefWriterTestBackend: catalog CAS response lost before it landed");
        }
        if (key == catalog_fault_key && catalog_cas_fault != CatalogCasFault::None)
        {
            const CatalogCasFault fault = std::exchange(catalog_cas_fault, CatalogCasFault::None);
            catalog_cas_fault_fired = true;
            if (fault == CatalogCasFault::CommitThenThrow)
            {
                auto result = CountingBackend::write(key, bytes, expected_value, access);
                if (!result.has_value())
                    return result;
                throw Poco::TimeoutException(
                    "RefWriterTestBackend: catalog CAS committed but its response was lost");
            }

            auto replacement = CountingBackend::write(key, catalog_replacement_bytes, expected_value, access);
            if (!replacement.has_value())
                return replacement;
            return std::unexpected(DB::Cas::Backend::RawConflict{});
        }
        return CountingBackend::write(key, bytes, expected_value, access);
    }

    std::expected<String, DB::Cas::Backend::RawConflict> createForTest(
        const String & key, const String & bytes, DB::Cas::TransportAccess & access)
    {
        recordRequestJournalEvent("PUT " + key);
        if (corrupt_count > 0 && !corrupt_key_substr.empty() && key.find(corrupt_key_substr) != String::npos)
        {
            --corrupt_count;
            /// A foreign writer lands a DIFFERENT object at this exact key; then our own response is lost.
            (void)CountingBackend::write(
                key, corrupt_foreign_bytes.empty() ? bytes + String("\x01_FOREIGN_DIFFERENT") : corrupt_foreign_bytes,
                std::nullopt, access);
            throw Poco::TimeoutException("RefWriterTestBackend: a foreign different object landed; response lost");
        }
        if (!fault_key_substr.empty() && key.find(fault_key_substr) != String::npos)
        {
            if (fault_skip > 0)
            {
                --fault_skip;
            }
            else if (fault_count > 0)
            {
                --fault_count;
                pending_delayed_write = {key, bytes};
                throw Poco::TimeoutException("RefWriterTestBackend: simulated ambiguous result (response lost)");
            }
        }
        {
            std::unique_lock lk(block_mutex);
            bool block_this = false;
            if (block_armed && key.find(block_substr) != String::npos)
            {
                if (!block_first_match_only)
                    block_this = true;                 /// block EVERY matching put (the original mode)
                else if (blocked_key.empty())
                {
                    blocked_key = key;                 /// first match: capture and block exactly this key
                    block_this = true;
                }
                else if (key == blocked_key)
                    block_this = true;                 /// the SAME captured key retried: keep blocking it
                /// a DIFFERENT matching key under first-match-only mode falls through unblocked
            }
            /// (I1) Independent per-key blocking: every matching key parks on its OWN release, unlike
            /// `block_armed` above (one shared gate released all-at-once). Lets a test park two DISTINCT
            /// `_snap/<id>` PUTs concurrently and release them in a chosen order.
            if (independent_block_armed && key.contains(independent_block_substr))
            {
                independent_blocked_keys.insert(key);
                block_cv.notify_all();
                block_cv.wait(lk, [&] { return independent_released_keys.contains(key); });
            }
            if (block_this)
            {
                block_entered = true;
                block_cv.notify_all();
                block_cv.wait(lk, [&] { return !block_armed; });
                /// On release, behave like `corrupt_key_substr` above instead of proceeding normally --
                /// a foreign writer landed DIFFERENT bytes at this exact key while we were parked, so
                /// our own attempt is a PROVEN conflict once the write engine's own settling read
                /// observes it. Lets a test make the recovery seal's write throw CORRUPTED_DATA from
                /// INSIDE the unlocked window, deterministically, instead of merely returning a
                /// non-Committed outcome.
                if (block_throw_corrupted_on_release)
                {
                    lk.unlock();
                    (void)CountingBackend::write(key, bytes + String("\x01_FOREIGN_DIFFERENT"), std::nullopt, access);
                    {
                        std::lock_guard g(block_mutex);
                        block_call_completed = true;
                    }
                    block_cv.notify_all();
                    throw Poco::TimeoutException(
                        "RefWriterTestBackend: a foreign different object landed on release; response lost");
                }
            }
        }
        auto r = CountingBackend::write(key, bytes, std::nullopt, access);
        {
            std::lock_guard g(block_mutex);
            block_call_completed = true;
        }
        block_cv.notify_all();
        return r;
    }
    /// See `createForTest`'s `block_this` branch. Set before spawning any thread that could race
    /// a create-shaped write, like `corrupt_key_substr`/`fault_key_substr` above -- not itself lock-protected.
    bool block_throw_corrupted_on_release = false;

    struct HeldWrite
    {
        String key;
        String bytes;
        String expected_bytes;
    };
    std::optional<HeldWrite> held_catalog_write;

    /// Delivers the kept catalog write the way the store would: it applies only if the object still holds
    /// the bytes it was sent against. Returns whether it applied.
    bool releaseHeldCatalogWrite()
    {
        catalog_cas_fault = CatalogCasFault::None;
        const auto held = std::exchange(held_catalog_write, std::nullopt);
        if (!held)
            return false;
        DB::Cas::tests::OperationForTest op(*this);
        const auto got = (*op).read(held->key, DB::Cas::Retry::once());
        if (!got || got->bytes != held->expected_bytes)
            return false;
        return std::holds_alternative<DB::Cas::Committed>((*op).replace(held->key, held->bytes, got->etag, DB::Cas::Retry::once()));
    }

    /// "Deliver" the earlier ambiguous write: the request DID eventually land server-side, the caller
    /// just never saw the ack. No-op if no fault has fired since the last delivery.
    void materializePendingDelayedWrite()
    {
        if (pending_delayed_write)
        {
            DB::Cas::tests::OperationForTest op(*this);
            (void)(*op).create(pending_delayed_write->first, pending_delayed_write->second, DB::Cas::Retry::once());
            pending_delayed_write.reset();
        }
    }

    /// Task 11: blocks EVERY create-shaped write whose key contains `armed_block_substr` until
    /// `releaseBlock()` is called, notifying `awaitBlockEntered()` the first time one is reached. Used
    /// to prove snapshot publication never holds up an unrelated concurrent append.
    void armPutBlock(const String & substr)
    {
        std::lock_guard g(block_mutex);
        block_substr = substr;
        block_armed = true;
        block_entered = false;
        block_call_completed = false;
        block_first_match_only = false;
        blocked_key.clear();
    }

    /// Task 11 (monotonic-adoption harness): block ONLY the FIRST create-shaped write whose key contains
    /// `substr`, capturing that exact key; every LATER put -- including a DIFFERENT `_snap/<id>` key --
    /// proceeds unblocked. Lets a test pin one in-flight publish's PUT mid-flight while a second,
    /// higher-id publish runs to completion, deterministically forcing the out-of-order overlap.
    void armPutBlockFirstMatchOnly(const String & substr)
    {
        std::lock_guard g(block_mutex);
        block_substr = substr;
        block_armed = true;
        block_entered = false;
        block_call_completed = false;
        block_first_match_only = true;
        blocked_key.clear();
    }
    /// Bounded: a publisher that never reaches the blocked PUT fails the test instead of hanging it.
    /// Returns false when no create-shaped write reached the block in time.
    bool awaitBlockEntered()
    {
        std::unique_lock lk(block_mutex);
        return block_cv.wait_for(lk, std::chrono::seconds(20), [&] { return block_entered; });
    }
    void releaseBlock()
    {
        {
            std::lock_guard g(block_mutex);
            block_armed = false;
        }
        block_cv.notify_all();
    }
    /// Blocks until the PREVIOUSLY-blocked create-shaped write call has actually RETURNED (not merely been
    /// unblocked) -- i.e. its underlying `CountingBackend::write` has completed. Deterministic,
    /// sleep-free way to observe a detached background caller's own work finishing when the TEST no
    /// longer holds anything (e.g. a Pool handle) that call would otherwise let it wait on.
    void awaitBlockedCallCompleted()
    {
        std::unique_lock lk(block_mutex);
        block_cv.wait(lk, [&] { return block_call_completed; });
    }

    /// (I1 regression harness) Arms independent per-key blocking for every create-shaped write matching
    /// `substr`: unlike `armPutBlock`/`armPutBlockFirstMatchOnly` (one shared release gate), each
    /// blocked key parks on ITS OWN release (`releaseKey`), so two distinct `_snap/<id>` PUTs can be
    /// parked concurrently -- both past their capture point, neither yet adopted -- and released in a
    /// chosen order. Needed to construct the small-candidate-adopts-before-a-larger-one-already-in-flight
    /// ordering that exercises `clampedCounterSub`'s actual clamp branch.
    void armPutBlockIndependently(const String & substr)
    {
        std::lock_guard g(block_mutex);
        independent_block_substr = substr;
        independent_block_armed = true;
        independent_blocked_keys.clear();
        independent_released_keys.clear();
    }
    /// Blocks until at least `n` distinct matching keys are currently parked.
    void awaitAtLeastNKeysBlocked(size_t n)
    {
        std::unique_lock lk(block_mutex);
        block_cv.wait(lk, [&] { return independent_blocked_keys.size() >= n; });
    }
    /// A snapshot of the keys currently parked under independent blocking.
    std::set<String> blockedKeysSnapshot()
    {
        std::lock_guard g(block_mutex);
        return independent_blocked_keys;
    }
    /// Releases exactly the given key; every OTHER independently-blocked key stays parked.
    void releaseKey(const String & key)
    {
        {
            std::lock_guard g(block_mutex);
            independent_released_keys.insert(key);
        }
        block_cv.notify_all();
    }

private:
    mutable std::mutex request_journal_mutex;
    std::vector<String> request_journal;
    std::mutex block_mutex;
    std::condition_variable block_cv;
    String block_substr;
    bool block_armed = false;
    bool block_entered = false;
    bool block_call_completed = false;
    bool block_first_match_only = false;
    String blocked_key;
    String independent_block_substr;
    bool independent_block_armed = false;
    std::set<String> independent_blocked_keys;
    std::set<String> independent_released_keys;
};

/// Every request the backend served, whatever its verb.
uint64_t totalRequests(const CountingBackend & backend)
{
    return backend.getTotal() + backend.headTotal() + backend.listTotal() + backend.writeTotal()
        + backend.deleteTotal() + backend.getStreamTotal() + backend.publishTotal();
}

/// Wedge the lane the way the engine reaches that state: EVERY attempt of the ref-log create is
/// unresolved, the settling read proves the key still absent, and the call gives up at its own retry
/// window having sent something -- which is the `sent_any` half of the wedge rule. A one-shot fault
/// cannot produce it: the reissue would settle the key and commit. So the fault is held armed for the
/// whole call and fully disarmed afterwards, because what every caller does next is a flush that must
/// reach the store normally.
///
/// The pacing assertions are what make a fixture whose sleep seam is not wired FAIL rather than sleep
/// the whole window out for real.
void driveToTheWedge(VirtualRetryClock & clock, RefWriterTestBackend & backend,
                     const std::function<void()> & drive)
{
    const size_t pauses_before = clock.pauseCount();
    const uint64_t clock_before = clock.nowMs();
    backend.fault_latched = true;
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, drive);
    backend.disarmFaults();
    EXPECT_GT(clock.pauseCount(), pauses_before + 1)
        << "the reissues must pace through the injected sleep, never a real one";
    EXPECT_LE(clock.longestPause(), 5000u) << "each pause is the engine's own capped full jitter";
    EXPECT_GE(clock.nowMs() - clock_before, 60000u)
        << "the give-up must be the call's own retry window, not a pre-attempt refusal";
}


}

/// ===================================================================================
/// Recovery (spec §Recovery / exact checkpoint grounding)
/// ===================================================================================

TEST(CASRefWriterRecovery, EmptyNamespaceRecoversToEmptyState)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/never_touched"};

    EXPECT_TRUE(store->listRefs(ns).empty());
    EXPECT_FALSE(store->resolveRef(ns, "anything").has_value());
    EXPECT_EQ(store->refRecoveryRestartsForTest(ns), 0u);
}

TEST(CASRefWriterNonMinting, ListRefsOnAbsentNamespaceDoesNotMutateCatalog)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/list_absent_non_minting"};
    const auto catalog_before = readOf(backend, layout.refCatalogKey());
    ASSERT_TRUE(catalog_before);
    backend->resetCounts();

    EXPECT_TRUE(store->listRefs(ns).empty());

    EXPECT_EQ(backend->putCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->putOverwriteCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->writeCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->deleteCount(layout.refCatalogKey()), 0u);
    const auto catalog_after = readOf(backend, layout.refCatalogKey());
    ASSERT_TRUE(catalog_after);
    EXPECT_EQ(catalog_after->bytes, catalog_before->bytes);
    EXPECT_EQ(tokenText(catalog_after->etag), tokenText(catalog_before->etag));
}

TEST(CASRefWriterRuntimeIdentity, ColdReadRejectsCatalogLifeReplacedWithoutLocalInvalidation)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/cold-read-catalog-aba"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, layout, ns, store->liveWriterEpoch());
    const CatalogEntry predecessor = catalogEntryOrThrow(backend, layout, ns);
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);

    std::mutex mutex;
    std::condition_variable cv;
    bool paused = false;
    bool resume = false;
    store->setReadableCatalogAfterObservationHookForTest([&]
    {
        std::unique_lock lock(mutex);
        paused = true;
        cv.notify_all();
        cv.wait(lock, [&] { return resume; });
    });

    std::exception_ptr stale_error;
    std::thread stale_reader([&]
    {
        try
        {
            (void)store->listRefs(ns);
        }
        catch (...)
        {
            stale_error = std::current_exception();
        }
    });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return paused; });
    }

    const CatalogEntry successor
        = replaceCatalogLifeForRuntimeRace(backend, layout, predecessor, UInt128{0xabc002});
    const NamespaceLifeId successor_life
        = NamespaceLifeId::fromCatalogEntry(successor.ns, successor.incarnation);
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(successor_life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = store->liveWriterEpoch(),
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt}, 1)));
    {
        std::lock_guard lock(mutex);
        resume = true;
    }
    cv.notify_all();
    stale_reader.join();
    store->setReadableCatalogAfterObservationHookForTest(nullptr);

    EXPECT_TRUE(stale_error) << "the stale catalog life was published instead of refused";
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);
    EXPECT_NO_THROW((void)store->listRefs(ns));
    ASSERT_TRUE(store->refTableLifeForTest(ns));
    EXPECT_EQ(*store->refTableLifeForTest(ns), successor_life);
}

TEST(CASRefWriterRuntimeIdentity, ColdReadRejectsReplacementByExternalPoolActor)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    PoolConfig external_config{.pool_prefix = "p", .server_root_id = "external-runtime-race"};
    auto external_store = Pool::open(backend, std::move(external_config));
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/external-catalog-runtime-publication"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, layout, ns, store->liveWriterEpoch());
    const CatalogEntry predecessor = catalogEntryOrThrow(backend, layout, ns);
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);

    CatalogEntry successor;
    store->setReadableCatalogAfterObservationHookForTest([&]
    {
        successor = replaceCatalogLifeForRuntimeRace(
            external_store->poolBackendPtr(), external_store->layout(), predecessor, UInt128{0xabc003});
        const NamespaceLifeId successor_life
            = NamespaceLifeId::fromCatalogEntry(successor.ns, successor.incarnation);
        OperationForTest successor_op(*external_store->poolBackendPtr());
        if (!std::holds_alternative<Committed>((*successor_op).create(
                external_store->layout().refCkptKey(successor_life),
                encodeRefCkptAtGeneration(RefCkpt{
                    .life_epoch = external_store->liveWriterEpoch(),
                    .checkpoint_snapshot_id = std::nullopt,
                    .last_epoch_seal = std::nullopt}, 1), Retry::standard())))
            throw std::runtime_error("test failed to publish external successor checkpoint");
    });

    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->listRefs(ns); });
    store->setReadableCatalogAfterObservationHookForTest(nullptr);

    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);
    EXPECT_NO_THROW((void)store->listRefs(ns));
    ASSERT_TRUE(store->refTableLifeForTest(ns));
    EXPECT_EQ(*store->refTableLifeForTest(ns),
        NamespaceLifeId::fromCatalogEntry(successor.ns, successor.incarnation));
}

/// The cold-reader revalidation is about THIS namespace's row, not whole-catalog stillness: an
/// unrelated namespace admitted between the two observations must not refuse the admission (that
/// refusal starved cold admissions under a parallel workload sharing one pool), while the target's
/// own row staying identical still publishes the runtime against the observed life.
TEST(CASRefWriterRuntimeIdentity, ColdReadAdmitsThroughUnrelatedCatalogMutationBetweenObservations)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/unrelated-catalog-runtime-publication"};
    const RootNamespace unrelated{"srv1/unrelated-catalog-row"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, layout, ns, store->liveWriterEpoch());
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);

    store->setReadableCatalogAfterObservationHookForTest([&]
    {
        DB::Cas::tests::fixture::admitLive(*backend, layout, unrelated);
    });

    EXPECT_NO_THROW((void)store->listRefs(ns));
    store->setReadableCatalogAfterObservationHookForTest(nullptr);

    EXPECT_NE(store->refTableRuntimeIdentityForTest(ns), 0u);
}

/// The per-row narrowing must not skip the second cut's ambiguity validation: an ALIASING incarnation
/// admitted between the two observations (another namespace stealing this life's incarnation --
/// physical life-owned keys use only the incarnation) leaves the target's own row byte-identical yet
/// must still refuse the admission. The whole-catalog comparison refused this implicitly; the
/// narrowed check must refuse it explicitly.
TEST(CASRefWriterRuntimeIdentity, ColdReadRejectsAliasingIncarnationAdmittedBetweenObservations)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/aliasing-incarnation-target"};
    const RootNamespace alias{"srv1/aliasing-incarnation-thief"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, layout, ns, store->liveWriterEpoch());
    const CatalogEntry target_row = catalogEntryOrThrow(backend, layout, ns);
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);

    store->setReadableCatalogAfterObservationHookForTest([&]
    {
        CatalogEntry thief;
        thief.ns = alias;
        thief.state = NsState::Creating;
        thief.incarnation = target_row.incarnation;
        thief.creator = CreatorFence{
            .server_root_id = "srv1", .writer_epoch = store->liveWriterEpoch(), .fence_generation = 1};
        casAdmitEntryForTest(backend, layout, 1, thief);
    });

    EXPECT_THROW((void)store->listRefs(ns), DB::Exception);
    store->setReadableCatalogAfterObservationHookForTest(nullptr);

    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);
}

TEST(CASRefWriterRuntimeIdentity, WarmReadableRuntimeDoesNotReadCatalog)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/warm-runtime-zero-catalog-get"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, layout, ns, store->liveWriterEpoch());

    EXPECT_NO_THROW((void)store->listRefs(ns));
    ASSERT_NE(store->refTableRuntimeIdentityForTest(ns), 0u);
    backend->resetCounts();

    EXPECT_NO_THROW((void)store->listRefs(ns));
    EXPECT_EQ(backend->getCount(layout.refCatalogKey()), 0u);
}

/// `DROP DETACHED PART` reaches this point lookup for a part that may already be absent. Its probe
/// must not turn a missing table namespace into a new catalog life.
TEST(CASRefWriterNonMinting, ResolveRefOnAbsentNamespaceDoesNotMutateCatalog)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/resolve_absent_non_minting"};
    const auto catalog_before = readOf(backend, layout.refCatalogKey());
    ASSERT_TRUE(catalog_before);
    backend->resetCounts();

    EXPECT_FALSE(store->resolveRef(ns, "detached_part").has_value());

    EXPECT_EQ(backend->putCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->putOverwriteCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->writeCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->deleteCount(layout.refCatalogKey()), 0u);
    const auto catalog_after = readOf(backend, layout.refCatalogKey());
    ASSERT_TRUE(catalog_after);
    EXPECT_EQ(catalog_after->bytes, catalog_before->bytes);
    EXPECT_EQ(tokenText(catalog_after->etag), tokenText(catalog_before->etag));
}

TEST(CASRefWriterNonMinting, DropNamespaceOnAbsentNamespaceDoesNotMutateCatalog)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/drop_absent_non_minting"};
    const auto catalog_before = readOf(backend, layout.refCatalogKey());
    ASSERT_TRUE(catalog_before);
    backend->resetCounts();

    store->dropNamespace(ns);

    EXPECT_EQ(backend->putCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->putOverwriteCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->writeCount(layout.refCatalogKey()), 0u);
    EXPECT_EQ(backend->deleteCount(layout.refCatalogKey()), 0u);
    const auto catalog_after = readOf(backend, layout.refCatalogKey());
    ASSERT_TRUE(catalog_after);
    EXPECT_EQ(catalog_after->bytes, catalog_before->bytes);
    EXPECT_EQ(tokenText(catalog_after->etag), tokenText(catalog_before->etag));
}

/// A table born by a log tail alone (no snapshot yet): `namespace_birth` with nothing else is a legal
/// Live-but-empty table.
TEST(CASRefWriterRecovery, BirthOnlyLogNoSnapshotRecoversToEmptyLiveTable)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/birth_only"};

    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{1, 1}, {namespaceBirthOp()}, std::nullopt});
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, 1},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt}, 1)));

    auto store = openPool(backend);
    EXPECT_TRUE(store->listRefs(ns).empty());
}

/// Empty base + birth log recovery (spec unit test list): birth and the first precommit->promote span
/// TWO separate log transactions with no snapshot at all.
TEST(CASRefWriterRecovery, BirthPlusPrecommitPromoteAcrossTwoLogsNoSnapshot)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/birth_then_promote"};
    const ManifestRef m1 = manifestRef(1, 1, 1);

    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{1, 1},
        {namespaceBirthOp(), publishCommittedOps("part_1", m1)[0]}, std::nullopt});
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{1, 2},
        {publishCommittedOps("part_1", m1)[1]}, std::nullopt});
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, 2},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt}, 1)));

    auto store = openPool(backend);
    const auto resolved = store->resolveRef(ns, "part_1");
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(resolved->manifest_id.ref, m1);
    EXPECT_EQ(resolved->manifest_id.root_namespace, ns);

    const auto refs = store->listRefs(ns);
    ASSERT_EQ(refs.size(), 1u);
    EXPECT_TRUE(refs.contains("part_1"));
}

TEST(CASRefWriterRecovery, TerminalGapBelowCheckpointFrontierIsCorruptionNotSameLifeRebirth)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/writer_terminal_gap"};

    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
        ns.string(), RefTxnId{1, 1}, {namespaceBirthOp()}, std::nullopt});
    RefOp remove;
    remove.kind = RefOpKind::RemoveNamespace;
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
        ns.string(), RefTxnId{1, 2}, {std::move(remove)}, std::nullopt});
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
        ns.string(), RefTxnId{2, 1}, {namespaceBirthOp()}, std::nullopt});
    writeRecoverableCkptForRawFixture(*backend, layout, ns, RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{2, 1},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = RefTxnId{1, 2},
    });

    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    const String next_log_key = layout.refLogKey(life, RefTxnId{2, 2});
    auto store = openPool(backend);
    const uint64_t installs_before = store->recoveryInstallCountForTest();

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { (void)store->listRefs(ns); });
    EXPECT_FALSE(store->refTableRecoveredForTest(ns));
    EXPECT_EQ(store->recoveryInstallCountForTest(), installs_before);

    EXPECT_ANY_THROW((void)publishEmptyPart(store, ns, "must_not_allocate"));
    EXPECT_EQ(backend->putCount(next_log_key), 0u)
        << "an unrecovered malformed life must not allocate the next writer position";
}

/// Latest snapshot plus tail recovery (spec unit test list): a snapshot covering ref "a", a tail that
/// drops "a" and publishes "b", and a STALE log at/below the snapshot id that must be ignored (its
/// content, if replayed, would corrupt the result -- proving the "ignore log keys at or below the
/// selected snapshot" rule).
TEST(CASRefWriterRecovery, SnapshotPlusTailRecovery)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/snap_tail"};
    const ManifestRef ma = manifestRef(1, 1, 1);
    const ManifestRef mb = manifestRef(1, 2, 1);

    /// A stale log BELOW the snapshot id would, if wrongly replayed, try to add "a" a second time
    /// (the snapshot already contains it) and throw -- proving it must be ignored, not merely benign.
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{1, 3},
        {namespaceBirthOp(), publishCommittedOps("a", ma)[0], publishCommittedOps("a", ma)[1]}, std::nullopt});
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
        .ns = ns.string(),
        .txn_id = RefTxnId{1, 5},
        .ops = publishCommittedOps("a", ma),
        .prev_epoch_seal = std::nullopt});
    writeRefSnapshotRaw(*backend, layout, minimalLiveSnapshot(ns.string(), RefTxnId{1, 5}, {committedRow("a", ma)}));

    std::vector<RefOp> tail_ops;
    tail_ops.push_back([&] { RefOp op; op.kind = RefOpKind::OwnerTransition;
        op.old_binding = RefOwnerBinding{RefOwnerKind::Committed, "a", ma}; return op; }());
    tail_ops.push_back(publishCommittedOps("b", mb)[0]);
    tail_ops.push_back(publishCommittedOps("b", mb)[1]);
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{1, 6}, tail_ops, std::nullopt});
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, 6},
        .checkpoint_snapshot_id = RefTxnId{1, 5},
        .last_epoch_seal = std::nullopt}, 1)));

    backend->resetCounts();
    auto store = openPool(backend);
    EXPECT_FALSE(store->resolveRef(ns, "a").has_value());
    const auto b = store->resolveRef(ns, "b");
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(b->manifest_id.ref, mb);
    EXPECT_EQ(store->listRefs(ns).size(), 1u);
    EXPECT_EQ(backend->getCount(layout.refLogKey(life, RefTxnId{1, 5})), 1u)
        << "recovery must validate the selected base's retained ordinary log";
    EXPECT_EQ(backend->getCount(layout.refSnapshotKey(life, RefTxnId{1, 5})), 1u)
        << "the fixture must reach and decode the selected base snapshot";
}

/// Restart-on-vanish (spec §Recovery): the checkpoint-named snapshot vanishes during its exact GET
/// while concurrent cleanup publishes a newer checkpoint base. Recovery must restart from the newer
/// exact checkpoint, not treat the vanish as corruption.
TEST(CASRefWriterRecovery, RestartOnVanishConvergesOnNewerSnapshot)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/vanish_race"};
    const ManifestRef ma = manifestRef(1, 1, 1);
    const ManifestRef mb = manifestRef(1, 2, 1);

    /// Stage B (Task 4-C): pin `ns` to the sentinel before the raw snapshot below -- `store->resolveRef`
    /// further down is a real production read that triggers `resolveNamespaceLife`, which for an
    /// UNADMITTED namespace mints a fresh RANDOM incarnation rather than adopting the sentinel the raw
    /// fixture writes at.
    DB::Cas::tests::fixture::admitLive(*backend, layout, ns);
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    const RefTxnId snap_x{1, 10};
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
        .ns = ns.string(),
        .txn_id = snap_x,
        .ops = publishCommittedOps("a", ma),
        .prev_epoch_seal = std::nullopt});
    writeRefSnapshotRaw(*backend, layout, minimalLiveSnapshot(ns.string(), snap_x, {committedRow("a", ma)}));
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, 10},
        .checkpoint_snapshot_id = snap_x,
        .last_epoch_seal = std::nullopt}, 1)));
    backend->vanish_once_keys.insert(layout.refSnapshotKey(life, snap_x));
    bool vanish_fired = false;
    backend->on_vanish_fire = [&]
    {
        vanish_fired = true;
        const RefTxnId snap_y{1, 20};
        DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
            .ns = ns.string(),
            .txn_id = snap_y,
            .ops = publishCommittedOps("b", mb),
            .prev_epoch_seal = std::nullopt});
        writeRefSnapshotRaw(*backend, layout, minimalLiveSnapshot(ns.string(), snap_y, {committedRow("b", mb)}));
        const auto before = readOf(backend, layout.refCkptKey(life));
        ASSERT_TRUE(before);
        CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
        CasOperation op = requests.admit();
        ASSERT_TRUE(std::holds_alternative<Committed>(op.replace(layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
            .life_epoch = 1,
            .committed_through = RefTxnId{1, 20},
            .checkpoint_snapshot_id = snap_y,
            .last_epoch_seal = std::nullopt}, 1), before->etag, Retry::standard())));
    };

    backend->resetCounts();
    auto store = openPool(backend);
    const auto b = store->resolveRef(ns, "b");
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(b->manifest_id.ref, mb);
    EXPECT_FALSE(store->resolveRef(ns, "a").has_value()) << "must converge on snapshot Y, not a mix of X and Y";
    EXPECT_EQ(store->refRecoveryRestartsForTest(ns), 1u);
    EXPECT_TRUE(vanish_fired) << "the fixture must reach the old snapshot GET and fire the replacement hook";
    EXPECT_FALSE(backend->vanish_once_keys.contains(layout.refSnapshotKey(life, snap_x)));
    EXPECT_EQ(backend->getCount(layout.refLogKey(life, snap_x)), 1u);
    EXPECT_EQ(backend->getCount(layout.refLogKey(life, RefTxnId{1, 20})), 1u);
}

/// A DIFFERENT valid object at the exact snapshot key (not merely absent) is corruption, never a
/// restart signal -- pins the boundary between "vanished" (restart) and "corrupt" (fail closed).
TEST(CASRefWriterRecovery, DifferentBytesAtSelectedSnapshotIsCorruptionNotRestart)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/corrupt_snap"};
    const RefTxnId snap_x{1, 10};

    /// A structurally-valid snapshot BODY, but for a DIFFERENT namespace, placed under `ns`'s own key
    /// (a copy-under-the-wrong-prefix scenario) -- decodeRefTableSnapshot's key/body cross-check must
    /// reject it, never treat it as a restart signal.
    /// Stage B (Task 4-C): pin `ns` to the sentinel before the raw write below -- `store->resolveRef`
    /// further down is a real production read that would otherwise mint a fresh RANDOM incarnation
    /// for this unadmitted namespace instead of adopting the sentinel the raw fixture writes at.
    DB::Cas::tests::fixture::admitLive(*backend, layout, ns);
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    const RootNamespace other_ns{"srv1/other"};
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
        .ns = ns.string(),
        .txn_id = snap_x,
        .ops = publishCommittedOps("anchor", manifestRef(1, 10, 1)),
        .prev_epoch_seal = std::nullopt});
    DB::Cas::RefTableSnapshot foreign;
    foreign.ns = other_ns.string();
    foreign.snapshot_id = snap_x;
    const String snapshot_key = layout.refSnapshotKey(life, snap_x);
    ASSERT_TRUE(createRaw(backend, snapshot_key,
        DB::Cas::sealObject(DB::Cas::FormatId::RefSnapshot, DB::Cas::encodeRefTableSnapshot(foreign))));
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = snap_x,
        .checkpoint_snapshot_id = snap_x,
        .last_epoch_seal = std::nullopt}, 1)));

    auto store = openPool(backend);
    backend->resetCounts();
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->resolveRef(ns, "anything"); });
    EXPECT_EQ(backend->getCount(layout.refLogKey(life, snap_x)), 1u)
        << "the matching ordinary log must be validated before the selected snapshot";
    EXPECT_EQ(backend->getCount(snapshot_key), 1u)
        << "the corruption must come from decoding the required checkpoint snapshot";
}

namespace
{

/// A namespace another server's GC erases while this server's recovery walks it. The erase runs in
/// `recovery_pre_first_request_hook_for_test`: after admission resolved the life, before the walk's first
/// request. An erase before the call would let cold write admission mint a new life instead.
class EraseDuringRecovery
{
public:
    EraseDuringRecovery() : slot(std::make_shared<Slot>()) {}

    PoolConfig config() const
    {
        PoolConfig config;
        config.recovery_pre_first_request_hook_for_test = [shared = slot]
        {
            std::function<void()> action;
            {
                std::lock_guard lock(shared->mutex);
                action = std::exchange(shared->action, {});
            }
            if (action)
            {
                action();
                shared->fired.store(true);
            }
        };
        return config;
    }

    /// Runs `action` once, inside the next recovery that reaches its first request.
    void arm(std::function<void()> action)
    {
        std::lock_guard lock(slot->mutex);
        slot->action = std::move(action);
        slot->fired.store(false);
    }

    bool fired() const { return slot->fired.load(); }

private:
    struct Slot
    {
        std::mutex mutex;
        std::function<void()> action;
        std::atomic<bool> fired{false};
    };
    std::shared_ptr<Slot> slot;
};

/// A cold, recoverable namespace holding the committed ref `part_1`, written without a pool.
NamespaceLifeId seedRecoverablePart(const BackendPtr & backend, const Layout & layout, const RootNamespace & ns)
{
    const ManifestRef m1 = manifestRef(1, 1, 1);
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{1, 1},
        {namespaceBirthOp(), publishCommittedOps("part_1", m1)[0]}, std::nullopt});
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{1, 2},
        {publishCommittedOps("part_1", m1)[1]}, std::nullopt});
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    if (!createRaw(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
            .life_epoch = 1,
            .committed_through = RefTxnId{1, 2},
            .checkpoint_snapshot_id = std::nullopt,
            .last_epoch_seal = std::nullopt}, 1)))
        throw std::runtime_error("test failed to seed the checkpoint");
    return life;
}

/// Rewrites the catalog without `ns`'s row, then adds `replacement` if given.
void rewriteCatalogRow(const BackendPtr & backend, const Layout & layout, const RootNamespace & ns,
                       const std::optional<CatalogEntry> & replacement)
{
    const CasRefCatalog::Snapshot before = readCatalogForTest(backend, layout);
    RefCatalog next = before.catalog;
    std::erase_if(next.entries, [&](const CatalogEntry & entry) { return entry.ns == ns; });
    if (replacement)
        next.entries.push_back(*replacement);
    std::sort(next.entries.begin(), next.entries.end(),
        [](const CatalogEntry & a, const CatalogEntry & b) { return a.ns.string() < b.ns.string(); });
    if (!before.etag || !replaceForTest(backend, layout.refCatalogKey(), encodeRefCatalog(next), *before.etag))
        throw std::runtime_error("test failed to rewrite the catalog row");
}

void deleteCkptForTest(const BackendPtr & backend, const Layout & layout, const NamespaceLifeId & life)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    (void)op.removeCurrent(layout.refCkptKey(life), Retry::standard());
}

/// What the janitor leaves of an erased life: no `_log`, no `_snap`, no `_ckpt`.
void deleteLifeObjectsForTest(const BackendPtr & backend, const Layout & layout, const NamespaceLifeId & life)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    String cursor;
    for (;;)
    {
        const ListPage page = op.list(layout.namespaceStreamPrefix(life), cursor, 1000, Retry::standard());
        for (const ListedKey & listed : page.keys)
            (void)op.removeCurrent(listed.key, Retry::standard());
        if (page.next_cursor.empty())
            break;
        cursor = page.next_cursor;
    }
    (void)op.removeCurrent(layout.refCkptKey(life), Retry::standard());
}

void eraseLifeForTest(const BackendPtr & backend, const Layout & layout, const NamespaceLifeId & life)
{
    rewriteCatalogRow(backend, layout, life.ns, std::nullopt);
    deleteLifeObjectsForTest(backend, layout, life);
}

void setCatalogRowRemovingForTest(const BackendPtr & backend, const Layout & layout, const NamespaceLifeId & life)
{
    rewriteCatalogRow(backend, layout, life.ns, CatalogEntry{
        .ns = life.ns, .state = NsState::Removing, .incarnation = life.incarnation, .removal_started_round = 1});
}

}

TEST(CASRefWriterRecovery, LifeErasedUnderTheWalkIsRemovedNotInstalled)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId written = seedRecoverablePart(backend, layout, RootNamespace{"srv1/erased_under_write"});
    const NamespaceLifeId read = seedRecoverablePart(backend, layout, RootNamespace{"srv1/erased_under_read"});

    {
        EraseDuringRecovery erase;
        auto store = openPoolWithConfig(backend, erase.config());
        erase.arm([&] { eraseLifeForTest(backend, layout, written); });
        expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { store->dropRef(written.ns, "part_1"); });
        EXPECT_TRUE(erase.fired());
        EXPECT_FALSE(store->refTableRecoveredForTest(written.ns));
    }
    {
        EraseDuringRecovery erase;
        auto store = openPoolWithConfig(backend, erase.config());
        erase.arm([&] { eraseLifeForTest(backend, layout, read); });
        EXPECT_EQ(store->resolveRef(read.ns, "part_1"), std::nullopt);
        EXPECT_TRUE(erase.fired());
        EXPECT_TRUE(store->listRefs(read.ns).empty());
    }
}

TEST(CASRefWriterRecovery, AbsentCkptOfAnErasedLifeIsNotCorruption)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId erased = seedRecoverablePart(backend, layout, RootNamespace{"srv1/ckpt_gone_row_gone"});
    const NamespaceLifeId live = seedRecoverablePart(backend, layout, RootNamespace{"srv1/ckpt_gone_row_live"});
    EraseDuringRecovery erase;
    auto store = openPoolWithConfig(backend, erase.config());

    erase.arm([&]
    {
        rewriteCatalogRow(backend, layout, erased.ns, std::nullopt);
        deleteCkptForTest(backend, layout, erased);
    });
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { store->dropRef(erased.ns, "part_1"); });
    EXPECT_TRUE(erase.fired());

    /// Control: the same missing `_ckpt` under a row that still names the life is corruption.
    erase.arm([&] { deleteCkptForTest(backend, layout, live); });
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->dropRef(live.ns, "part_1"); });
    EXPECT_TRUE(erase.fired());
}

TEST(CASRefWriterRecovery, CreatingRowIsNotAConfirmation)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/row_back_to_creating"});
    EraseDuringRecovery erase;
    auto store = openPoolWithConfig(backend, erase.config());
    const uint64_t installs_before = store->recoveryInstallCountForTest();

    /// The objects stay, so the walk itself succeeds: only the confirmation can refuse the install.
    erase.arm([&]
    {
        rewriteCatalogRow(backend, layout, life.ns, CatalogEntry{
            .ns = life.ns, .state = NsState::Creating, .incarnation = life.incarnation,
            .creator = CreatorFence{.server_root_id = "other", .writer_epoch = 1, .fence_generation = 1}});
    });
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { store->dropRef(life.ns, "part_1"); });
    EXPECT_TRUE(erase.fired());
    EXPECT_FALSE(store->refTableRecoveredForTest(life.ns));
    EXPECT_EQ(store->recoveryInstallCountForTest(), installs_before);
}

TEST(CASRefWriterRecovery, PresenceProbeOverAnErasedLifeDoesNotThrow)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId erased = seedRecoverablePart(backend, layout, RootNamespace{"srv1/probe_erased"});
    const NamespaceLifeId reborn = seedRecoverablePart(backend, layout, RootNamespace{"srv1/probe_reborn"});
    setCatalogRowRemovingForTest(backend, layout, erased);
    setCatalogRowRemovingForTest(backend, layout, reborn);
    EraseDuringRecovery erase;
    auto store = openPoolWithConfig(backend, erase.config());

    erase.arm([&] { eraseLifeForTest(backend, layout, erased); });
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(erased.ns));
    EXPECT_TRUE(erase.fired());

    erase.arm([&]
    {
        eraseLifeForTest(backend, layout, reborn);
        rewriteCatalogRow(backend, layout, reborn.ns, CatalogEntry{
            .ns = reborn.ns, .state = NsState::Live, .incarnation = reborn.incarnation + 1});
    });
    EXPECT_TRUE(store->namespaceStillLogicallyPresent(reborn.ns));
    EXPECT_TRUE(erase.fired());
}

/// Each reader whose recovery finds the life erased answers as for a name without a row, without an error.
TEST(CASRefWriterRecovery, ReadersOfALifeErasedUnderTheWalkAnswerAbsent)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    EraseDuringRecovery erase;
    auto store = openPoolWithConfig(backend, erase.config());

    struct Row
    {
        String name;
        std::function<bool(const RootNamespace &)> answers_absent;
    };
    const std::vector<Row> rows{
        {"list_refs", [&](const RootNamespace & ns) { return store->listRefs(ns).empty(); }},
        {"has_any_ref_with_prefix", [&](const RootNamespace & ns) { return !store->hasAnyRefWithPrefix(ns, ""); }},
        {"files_life_if_readable", [&](const RootNamespace & ns) { return !store->namespaceFilesLifeIfReadable(ns); }},
        {"drop_namespace", [&](const RootNamespace & ns) { return store->dropNamespace(ns).committed_refs == 0; }},
    };
    for (const Row & row : rows)
    {
        SCOPED_TRACE(row.name);
        const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/erased_reader_" + row.name});
        const uint64_t installs_before = store->recoveryInstallCountForTest();
        erase.arm([&] { eraseLifeForTest(backend, layout, life); });
        bool absent = false;
        ASSERT_NO_THROW(absent = row.answers_absent(life.ns));
        EXPECT_TRUE(absent);
        EXPECT_TRUE(erase.fired());
        EXPECT_EQ(store->recoveryInstallCountForTest(), installs_before);
        EXPECT_EQ(store->refTableLifeForTest(life.ns), std::nullopt);
    }
}

namespace
{

/// Parks the first recovery that reaches its first request, so a second caller of the same runtime
/// queues behind it. Later recoveries pass through.
struct ParkedRecovery
{
    std::atomic<bool> armed{true};
    DB::Cas::tests::ManualBarrier barrier;
    std::atomic<bool> throw_on_release{false};

    static PoolConfig config(const std::shared_ptr<ParkedRecovery> & park)
    {
        PoolConfig config;
        config.recovery_pre_first_request_hook_for_test = [park]
        {
            if (!park->armed.exchange(false))
                return;
            park->barrier.arriveAndWait();
            if (park->throw_on_release.load())
                throw DB::Exception(DB::ErrorCodes::ABORTED, "test: the parked recovery fails");
        };
        return config;
    }
};

/// Bounded yield-poll; the bound only catches a hang.
bool recoveryWaiterParked(const PoolPtr & store, const RootNamespace & ns)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (store->refRecoveryWaitersForTest(ns) == 0)
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::yield();
    }
    return true;
}

/// Runs `call` twice on one runtime: the first recovery parks, the second caller waits on it, then
/// `while_parked` runs and the first recovery resumes. Returns both futures.
template <typename Call>
auto runWithAWaiter(const std::shared_ptr<ParkedRecovery> & park, const PoolPtr & store, const RootNamespace & ns,
                    Call call, const std::function<void()> & while_parked)
{
    auto first = std::async(std::launch::async, call);
    park->barrier.waitUntilArrived();
    auto second = std::async(std::launch::async, call);
    const bool parked = recoveryWaiterParked(store, ns);
    while_parked();
    park->barrier.release();
    EXPECT_TRUE(parked) << "the second caller must wait on the first caller's recovery";
    return std::make_pair(std::move(first), std::move(second));
}

}

/// A caller that waited on a recovery which found the life erased answers as the recoverer does.
TEST(CASRefWriterRecovery, WaiterOnARecoveryThatFindsTheLifeErasedAnswersAbsent)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/waiter_erased_read"});
    const auto park = std::make_shared<ParkedRecovery>();
    auto store = openPoolWithConfig(backend, ParkedRecovery::config(park));

    /// The objects stay, so the walk succeeds and only the catalog confirmation finds the life gone.
    auto [first, second] = runWithAWaiter(park, store, life.ns,
        [&] { return store->resolveRef(life.ns, "part_1"); },
        [&] { rewriteCatalogRow(backend, layout, life.ns, std::nullopt); });
    EXPECT_EQ(first.get(), std::nullopt);
    std::optional<Resolved> waiter_answer;
    ASSERT_NO_THROW(waiter_answer = second.get());
    EXPECT_EQ(waiter_answer, std::nullopt);
}

TEST(CASRefWriterRecovery, PresenceProbeWaitingOnARecoveryThatFindsTheLifeErasedDoesNotThrow)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/waiter_erased_probe"});
    setCatalogRowRemovingForTest(backend, layout, life);
    const auto park = std::make_shared<ParkedRecovery>();
    auto store = openPoolWithConfig(backend, ParkedRecovery::config(park));

    auto [first, second] = runWithAWaiter(park, store, life.ns,
        [&] { return store->namespaceStillLogicallyPresent(life.ns); },
        [&] { rewriteCatalogRow(backend, layout, life.ns, std::nullopt); });
    EXPECT_FALSE(first.get());
    bool waiter_present = true;
    ASSERT_NO_THROW(waiter_present = second.get());
    EXPECT_FALSE(waiter_present);
}

/// Control: a waiter on a recovery that failed runs a recovery of its own.
TEST(CASRefWriterRecovery, WaiterOnAFailedRecoveryRecoversItself)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/waiter_failed_recovery"});
    const auto park = std::make_shared<ParkedRecovery>();
    park->throw_on_release = true;
    auto store = openPoolWithConfig(backend, ParkedRecovery::config(park));
    const uint64_t installs_before = store->recoveryInstallCountForTest();

    auto [first, second] = runWithAWaiter(park, store, life.ns,
        [&] { return store->resolveRef(life.ns, "part_1"); },
        [] {});
    expectThrowsCode(DB::ErrorCodes::ABORTED, [&] { (void)first.get(); });
    EXPECT_TRUE(second.get().has_value());
    EXPECT_EQ(store->recoveryInstallCountForTest(), installs_before + 1);
}

namespace
{

/// Leaves `part_1`'s lane in `NeedsRecovery`: a `published_at` update becomes durable, then the lease
/// deadline is reached before its install. The deadline is restored, so the same admission recovers.
void strandAppendUnderLostDeadline(const PoolPtr & store, const RootNamespace & ns)
{
    Pool * const pool = store.get();
    store->setCarveHookForTest([pool](CasRefLedger::CarvePhaseForTest phase)
    {
        if (phase == CasRefLedger::CarvePhaseForTest::PostDurableInstall)
            pool->setMountDeadline(pool->bootMsNow());
    });
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&]
    {
        store->updateRefPublishedAt(ns, "part_1", [](RefPublishedAtUpdate & update) { update.published_at_ms = 17; });
    });
    store->setCarveHookForTest(nullptr);
    store->setMountDeadline(store->bootMsNow() + 600'000);
    ASSERT_EQ(store->laneStateForTest(ns), RefLaneState::NeedsRecovery);
}

}

/// An append whose own recovery finds the life erased retries later, naming the removed life.
TEST(CASRefWriterRecovery, AppendWhoseRecoveryFindsTheLifeErasedRetriesLater)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/append_erased_under_recovery"});
    EraseDuringRecovery erase;
    auto store = openPoolWithConfig(backend, erase.config());
    ASSERT_TRUE(store->resolveRef(life.ns, "part_1").has_value());

    /// After admission resolved the recovered runtime and before the append recovers it again.
    bool captured = false;
    store->setAppendAfterRuntimeCaptureHookForTest([&]
    {
        if (std::exchange(captured, true))
            return;
        strandAppendUnderLostDeadline(store, life.ns);
        erase.arm([&] { eraseLifeForTest(backend, layout, life); });
    });
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "the catalog no longer names life",
        [&] { store->dropRef(life.ns, "part_1"); });
    store->setAppendAfterRuntimeCaptureHookForTest(nullptr);
    EXPECT_TRUE(captured);
    EXPECT_TRUE(erase.fired());
    EXPECT_EQ(store->refTableLifeForTest(life.ns), std::nullopt);
}

/// A caller that reaches the runtime after its recovery found the life erased, without waiting on it,
/// answers `LifeRemoved` and sends nothing.
TEST(CASRefWriterRecovery, CallerAfterARecoveryThatFoundTheLifeErasedStartsNoRecovery)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/after_erased_recovery"});
    EraseDuringRecovery erase;
    auto store = openPoolWithConfig(backend, erase.config());
    ASSERT_TRUE(store->resolveRef(life.ns, "part_1").has_value());

    const auto requests = [&]
    {
        return std::vector<uint64_t>{backend->getTotal(), backend->headTotal(), backend->listTotal(),
                                     backend->writeTotal(), backend->deleteTotal()};
    };

    /// The append holds its runtime; a nested read recovers that runtime first and finds the life erased.
    bool captured = false;
    std::vector<uint64_t> requests_after_nested_read;
    store->setAppendAfterRuntimeCaptureHookForTest([&]
    {
        if (std::exchange(captured, true))
            return;
        strandAppendUnderLostDeadline(store, life.ns);
        erase.arm([&] { eraseLifeForTest(backend, layout, life); });
        EXPECT_EQ(store->resolveRef(life.ns, "part_1"), std::nullopt);
        EXPECT_TRUE(erase.fired());
        requests_after_nested_read = requests();
    });
    const uint64_t installs_before = store->recoveryInstallCountForTest();
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "the catalog no longer names life",
        [&] { store->dropRef(life.ns, "part_1"); });
    store->setAppendAfterRuntimeCaptureHookForTest(nullptr);
    ASSERT_TRUE(captured);
    EXPECT_EQ(requests(), requests_after_nested_read);
    EXPECT_EQ(store->recoveryInstallCountForTest(), installs_before);
}

/// A resident life that its recovery finds erased hands the write to cold admission, which births a new life.
TEST(CASRefWriterRecovery, ResidentLifeErasedUnderItsRecoveryFallsToColdAdmission)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/resident_erased_under_recovery"});
    EraseDuringRecovery erase;
    auto store = openPoolWithConfig(backend, erase.config());
    ASSERT_TRUE(store->resolveRef(life.ns, "part_1").has_value());
    strandAppendUnderLostDeadline(store, life.ns);

    erase.arm([&] { eraseLifeForTest(backend, layout, life); });
    expectThrowsCode(DB::ErrorCodes::FILE_DOESNT_EXIST, [&] { store->dropRef(life.ns, "part_1"); });
    EXPECT_TRUE(erase.fired());
    const std::optional<NamespaceLifeId> reborn = lifeIfCatalogedForTest(backend, layout, life.ns);
    ASSERT_TRUE(reborn);
    EXPECT_NE(reborn->incarnation, life.incarnation);
    EXPECT_EQ(store->refTableLifeForTest(life.ns), reborn);
}

TEST(CASRefWriterRecovery, ConfirmationCostsOneCatalogReadPerInstall)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/confirm_cost"});
    auto store = openPool(backend);

    const size_t catalog_reads_before = backend->getCount(layout.refCatalogKey());
    ASSERT_TRUE(store->resolveRef(life.ns, "part_1").has_value());
    /// Cold read admission reads the catalog twice; the confirmation after the walk is the third.
    EXPECT_EQ(backend->getCount(layout.refCatalogKey()) - catalog_reads_before, 3u);
}

/// ===================================================================================
/// Append lane: request cost + batching (spec §Common Mutation Path / §Local Batching Queue)
/// ===================================================================================

TEST(CASRefWriterAppendLane, PositiveAppendIsOneCreate)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/one_request_positive"};
    publishEmptyPart(store, ns, "a");
    ASSERT_TRUE(store->resolveRef(ns, "a").has_value());
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const String ckpt_key = store->layout().refCkptKey(life);
    const String log_prefix = store->layout().namespaceStreamPrefix(life) + "_log/";
    const uint64_t ckpt_gets = backend->getCount(ckpt_key);
    const uint64_t ckpt_writes = backend->writeCount(ckpt_key);
    const uint64_t catalog_gets = backend->getCount(store->layout().refCatalogKey());
    const uint64_t total = totalRequests(*backend);
    backend->clearRequestJournal();

    store->updateRefPublishedAt(ns, "a", [](RefPublishedAtUpdate & update) { update.published_at_ms = 17; });

    EXPECT_EQ(totalRequests(*backend) - total, 1u);
    const std::vector<String> journal = backend->requestJournal();
    ASSERT_EQ(journal.size(), 1u) << ::testing::PrintToString(journal);
    EXPECT_EQ(journal[0].find("PUT " + log_prefix), 0u) << journal[0];
    EXPECT_EQ(backend->getCount(store->layout().refCatalogKey()), catalog_gets);
    EXPECT_EQ(backend->getCount(ckpt_key), ckpt_gets);
    EXPECT_EQ(backend->writeCount(ckpt_key), ckpt_writes);
}

/// The rename of a committed part, one of the appends of every insert.
TEST(CASRefWriterAppendLane, MoveAppendIsOneCreate)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/one_request_move"};
    const ManifestId id = publishEmptyPart(store, ns, "tmp_a");
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const String log_prefix = store->layout().namespaceStreamPrefix(life) + "_log/";
    CachedPartFolderAccess access(store);
    const uint64_t catalog_gets = backend->getCount(store->layout().refCatalogKey());
    const uint64_t total = totalRequests(*backend);
    backend->clearRequestJournal();

    EXPECT_TRUE(access.moveRefExact({ns, "tmp_a"}, {ns, "a"}, id.ref));

    EXPECT_EQ(totalRequests(*backend) - total, 1u);
    const std::vector<String> journal = backend->requestJournal();
    ASSERT_EQ(journal.size(), 1u) << ::testing::PrintToString(journal);
    EXPECT_EQ(journal[0].find("PUT " + log_prefix), 0u) << journal[0];
    EXPECT_EQ(backend->getCount(store->layout().refCatalogKey()), catalog_gets);
    EXPECT_TRUE(store->resolveRef(ns, "a"));
}

TEST(CASRefWriterAppendLane, RefRemovalIsOneRequest)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/one_request_removal"};
    publishEmptyPart(store, ns, "a");
    ASSERT_TRUE(store->resolveRef(ns, "a").has_value());
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const String log_prefix = store->layout().namespaceStreamPrefix(life) + "_log/";
    const uint64_t total = totalRequests(*backend);
    backend->clearRequestJournal();

    store->dropRef(ns, "a");

    EXPECT_EQ(totalRequests(*backend) - total, 1u);
    const std::vector<String> journal = backend->requestJournal();
    ASSERT_EQ(journal.size(), 1u);
    EXPECT_EQ(journal[0].find("PUT " + log_prefix), 0u) << journal[0];
}

TEST(CASRefWriterAppendLane, PartPublishCostsTwoLogCreatesAndNoCatalogOrCkptRequest)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/one_request_part"};
    publishEmptyPart(store, ns, "part_1");
    publishEmptyPart(store, ns, "part_2");
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const String ckpt_key = store->layout().refCkptKey(life);
    const String log_prefix = store->layout().namespaceStreamPrefix(life) + "_log/";
    const auto log_keys = [&]
    {
        size_t n = 0;
        for (const ListedKey & listed : listForTest(backend, log_prefix, "", 1000).keys)
            n += listed.key.starts_with(log_prefix) ? 1 : 0;
        return n;
    };

    /// The fixture's own catalog admission runs first; the part's requests are counted from here.
    auto build = startBuildFor(store, ns, "part_3");
    const size_t logs_before = log_keys();
    const uint64_t ckpt_gets = backend->getCount(ckpt_key);
    const uint64_t ckpt_writes = backend->writeCount(ckpt_key);
    const uint64_t catalog_gets = backend->getCount(store->layout().refCatalogKey());
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, "part_3", id);
    build->promote(ns, "part_3", build->buildId(), id);

    const size_t new_logs = log_keys() - logs_before;
    EXPECT_EQ(new_logs, 2u);
    EXPECT_EQ(backend->getCount(store->layout().refCatalogKey()) - catalog_gets, 0u);
    EXPECT_EQ(backend->getCount(ckpt_key), ckpt_gets);
    EXPECT_EQ(backend->writeCount(ckpt_key), ckpt_writes);
}

/// The requests of an insert into a warm namespace, from the manifest to the move to the final name: one manifest
/// create and three ref-log creates (precommit, publish under the temporary name, move), nothing else.
TEST(CASRefWriterAppendLane, InsertIsOneManifestCreateAndThreeLogCreates)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/one_request_insert"};
    publishEmptyPart(store, ns, "all_1_1_0");
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const String log_prefix = store->layout().namespaceStreamPrefix(life) + "_log/";
    const String manifest_prefix = store->layout().casManifestsPrefix();
    auto build = startBuildFor(store, ns, "tmp_insert_all_2_2_0");
    CachedPartFolderAccess access(store);
    const uint64_t total = totalRequests(*backend);
    backend->clearRequestJournal();

    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, "tmp_insert_all_2_2_0", id);
    build->promote(ns, "tmp_insert_all_2_2_0", build->buildId(), id);
    EXPECT_TRUE(access.moveRefExact({ns, "tmp_insert_all_2_2_0"}, {ns, "all_2_2_0"}, id.ref));

    EXPECT_EQ(totalRequests(*backend) - total, 4u);
    const std::vector<String> journal = backend->requestJournal();
    ASSERT_EQ(journal.size(), 4u) << ::testing::PrintToString(journal);
    EXPECT_EQ(journal[0].find("PUT " + manifest_prefix), 0u) << journal[0];
    for (size_t i = 1; i < journal.size(); ++i)
        EXPECT_EQ(journal[i].find("PUT " + log_prefix), 0u) << journal[i];
    EXPECT_TRUE(store->resolveRef(ns, "all_2_2_0"));
}

TEST(CASRefWriterAppendLane, CommittedChunkInstallsBeforeAck)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/warm"};
    publishEmptyPart(store, ns, "part_1");
    publishEmptyPart(store, ns, "part_2");
    ASSERT_TRUE(store->resolveRef(ns, "part_1").has_value());
    ASSERT_TRUE(store->resolveRef(ns, "part_2").has_value());

    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const String log_prefix = store->layout().namespaceStreamPrefix(life) + "_log/";
    const String ckpt_key = store->layout().refCkptKey(life);
    backend->clearRequestJournal();
    const uint64_t list_before = backend->listTotal();
    const uint64_t put_before = backend->putTotal();
    const uint64_t ckpt_get_before = backend->getCount(ckpt_key);
    const uint64_t ckpt_cas_before = backend->writeCount(ckpt_key);

    std::mutex mutex;
    std::condition_variable cv;
    bool pre_carve_entered = false;
    bool post_install_entered = false;
    bool release_post_install = false;
    bool follower_returned = false;
    store->setRefPreCarveHookForTest([&]
    {
        std::unique_lock lock(mutex);
        if (pre_carve_entered)
            return;
        pre_carve_entered = true;
        cv.notify_all();
        cv.wait(lock, [&] { return store->refQueuePendingForTest(ns) >= 2; });
    });
    store->setCarveHookForTest([&](CasRefLedger::CarvePhaseForTest phase)
    {
        if (phase != CasRefLedger::CarvePhaseForTest::PostInstallPreAck)
            return;
        backend->recordRequestJournalEvent("INSTALL");
        std::unique_lock lock(mutex);
        post_install_entered = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release_post_install; });
    });

    std::exception_ptr leader_error;
    std::exception_ptr follower_error;
    std::thread leader([&]
    {
        try
        {
            store->dropRef(ns, "part_1");
        }
        catch (...)
        {
            leader_error = std::current_exception();
        }
    });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return pre_carve_entered; });
    }
    std::thread follower([&]
    {
        try
        {
            store->dropRef(ns, "part_2");
            backend->recordRequestJournalEvent("FOLLOWER ACK");
            {
                std::lock_guard lock(mutex);
                follower_returned = true;
            }
            cv.notify_all();
        }
        catch (...)
        {
            follower_error = std::current_exception();
        }
    });
    while (store->refQueuePendingForTest(ns) < 2)
        std::this_thread::yield();
    cv.notify_all();
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return post_install_entered; });
    }

    bool follower_returned_before_release = false;
    {
        std::lock_guard lock(mutex);
        follower_returned_before_release = follower_returned;
    }
    std::exception_ptr observation_error;
    bool part_1_visible = true;
    bool part_2_visible = true;
    try
    {
        part_1_visible = store->resolveRef(ns, "part_1").has_value();
        part_2_visible = store->resolveRef(ns, "part_2").has_value();
    }
    catch (...)
    {
        observation_error = std::current_exception();
    }
    {
        std::lock_guard lock(mutex);
        release_post_install = true;
    }
    cv.notify_all();
    leader.join();
    follower.join();
    store->setRefPreCarveHookForTest(nullptr);
    store->setCarveHookForTest(nullptr);

    EXPECT_FALSE(follower_returned_before_release)
        << "a co-batched waiter returned before the installed transaction was acknowledged";
    EXPECT_FALSE(observation_error);
    EXPECT_FALSE(part_1_visible);
    EXPECT_FALSE(part_2_visible)
        << "both co-batched mutations must be visible before either waiter can return success";
    EXPECT_FALSE(leader_error);
    EXPECT_FALSE(follower_error);
    EXPECT_EQ(backend->listTotal(), list_before) << "a warm mutation performs no LIST";
    EXPECT_EQ(backend->putTotal(), put_before + 1) << "exactly one body PUT with create-if-absent";
    EXPECT_EQ(backend->getCount(ckpt_key), ckpt_get_before) << "a committed chunk reads no checkpoint";
    EXPECT_EQ(backend->writeCount(ckpt_key), ckpt_cas_before) << "a committed chunk writes no checkpoint";

    const std::vector<String> journal = backend->requestJournal();
    ASSERT_EQ(journal.size(), 3u);
    EXPECT_EQ(journal[0].find("PUT " + log_prefix), 0u) << journal[0];
    EXPECT_EQ(journal[1], "INSTALL");
    EXPECT_EQ(journal[2], "FOLLOWER ACK");
}

/// Phase 3 (reftable-cow-map materialization): each of these N
/// publishes is its own isolated (unbatched) flush touching exactly one NEW ref -- if
/// `flushRefBatch` did not materialize `rt->state.committed` after installing each flush's
/// transaction, the overlay would grow by ~1 entry per flush and this would read back ~N,
/// defeating the whole point of the COW map for a long-running table.
TEST(CASRefWriterAppendLane, MaterializeKeepsOverlaySmallAcrossManyIsolatedFlushes)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/cowmap"};

    constexpr int kRefs = 20;
    for (int i = 0; i < kRefs; ++i)
        publishEmptyPart(store, ns, "ref" + std::to_string(i));

    EXPECT_LE(store->committedOverlayEntriesForTest(ns), 1u);
    EXPECT_EQ(store->listRefs(ns).size(), static_cast<size_t>(kRefs));   /// sanity: all N really committed
}

/// `B` compatible queued mutations share one create (spec §Writer Budget).
TEST(CASRefWriterAppendLane, CompatibleMutationsShareOneCreate)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/cobatch"};
    publishEmptyPart(store, ns, "a");
    publishEmptyPart(store, ns, "b");
    ASSERT_TRUE(store->resolveRef(ns, "a").has_value());
    ASSERT_TRUE(store->resolveRef(ns, "b").has_value());

    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    store->setRefPreCarveHookForTest([&]
    {
        std::unique_lock lk(m);
        if (entered)
            return;   /// only the leader's own first carve blocks; a second flush (if any) proceeds
        entered = true;
        cv.notify_all();
        cv.wait(lk, [&] { return store->refQueuePendingForTest(ns) >= 2; });
    });

    const uint64_t put_before = backend->putTotal();
    std::thread t_a([&] { store->dropRef(ns, "a"); });
    {
        std::unique_lock lk(m);
        cv.wait(lk, [&] { return entered; });
    }
    std::thread t_b([&] { store->dropRef(ns, "b"); });
    while (store->refQueuePendingForTest(ns) < 2)
        std::this_thread::yield();
    cv.notify_all();   /// wakes the pre-carve hook's own wait once its predicate (>=2 pending) holds
    t_a.join();
    t_b.join();
    store->setRefPreCarveHookForTest(nullptr);

    EXPECT_EQ(backend->putTotal(), put_before + 1) << "both drops must land in ONE created log object";
    EXPECT_FALSE(store->resolveRef(ns, "a").has_value());
    EXPECT_FALSE(store->resolveRef(ns, "b").has_value());
}

/// An invalid queued request returns its own exception without entering the transaction; the
/// co-batched neighbor still lands, in the SAME one create.
TEST(CASRefWriterAppendLane, InvalidBatchEntryGetsOwnExceptionBatchSurvives)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/invalid_entry"};
    publishEmptyPart(store, ns, "good");

    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    store->setRefPreCarveHookForTest([&]
    {
        std::unique_lock lk(m);
        if (entered)
            return;
        entered = true;
        cv.notify_all();
        cv.wait(lk, [&] { return store->refQueuePendingForTest(ns) >= 2; });
    });

    const uint64_t put_before = backend->putTotal();
    std::exception_ptr bad_error;
    std::thread t_bad([&]
    {
        try { store->dropRef(ns, "does_not_exist"); }
        catch (...) { bad_error = std::current_exception(); }
    });
    {
        std::unique_lock lk(m);
        cv.wait(lk, [&] { return entered; });
    }
    std::thread t_good([&] { store->dropRef(ns, "good"); });
    while (store->refQueuePendingForTest(ns) < 2)
        std::this_thread::yield();
    cv.notify_all();
    t_bad.join();
    t_good.join();
    store->setRefPreCarveHookForTest(nullptr);

    ASSERT_TRUE(bad_error != nullptr) << "the invalid item's OWN caller must receive its exception";
    expectThrowsCode(DB::ErrorCodes::FILE_DOESNT_EXIST, [&] { std::rethrow_exception(bad_error); });
    EXPECT_EQ(backend->putTotal(), put_before + 1) << "the survivor's own transaction still costs one create";
    EXPECT_FALSE(store->resolveRef(ns, "good").has_value()) << "the innocent co-batched drop must land";
}

/// ===================================================================================
/// Append lane: wedge semantics (spec §Writer-Side Linearization)
/// ===================================================================================

TEST(CASRefWriterAppendLane, WedgedLaneBlocksSameTableWhileOtherTableProceeds)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns_a{"srv1/wedge_a"};
    const RootNamespace ns_b{"srv1/wedge_b"};
    publishEmptyPart(store, ns_a, "x");
    publishEmptyPart(store, ns_a, "x_second");
    publishEmptyPart(store, ns_b, "y");

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns_a)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns_a, "x"); });
    EXPECT_TRUE(store->refLaneWedgedForTest(ns_a));

    /// A different table proceeds normally while ns_a stays wedged.
    EXPECT_NO_THROW(store->dropRef(ns_b, "y"));
    EXPECT_FALSE(store->resolveRef(ns_b, "y").has_value());

    /// Retrying ns_a does not allocate a later id -- it re-attempts the SAME one. The wedge's key was
    /// never actually written (the fault never wrote through), and under the every-attempt rule the
    /// retry is a conditional CREATE of the same bytes rather than a bare read: it lands, which makes
    /// the wedged transaction durable and adopts it. That is the point of the rule -- a bare read could
    /// only ever report "absent", which is not a rejection, and the lane would stay wedged forever over
    /// a key nothing had written. See `gtest_cas_ref_wedge_every_attempt.cpp` for the full rule.
    EXPECT_NO_THROW(store->dropRef(ns_a, "x_second"));
    EXPECT_FALSE(store->refLaneWedgedForTest(ns_a)) << "the retry's own create resolves the lane";
    EXPECT_FALSE(store->resolveRef(ns_a, "x").has_value()) << "the wedged drop was adopted on resolution";
}

TEST(CASRefWriterAppendLane, WedgedAppendObservedDurableAppliesBeforeNextId)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/wedge_unwedge"};
    publishEmptyPart(store, ns, "x");
    publishEmptyPart(store, ns, "y");

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns, "x"); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    ASSERT_TRUE(store->resolveRef(ns, "x").has_value()) << "not yet applied while wedged";

    /// The earlier request eventually lands server-side; the caller just never saw the ack.
    backend->materializePendingDelayedWrite();

    /// A later mutation on the SAME table first resolves the wedge (applying "drop x" to cache) BEFORE
    /// allocating its own next id (which drops "y").
    EXPECT_NO_THROW(store->dropRef(ns, "y"));

    EXPECT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_FALSE(store->resolveRef(ns, "x").has_value()) << "the wedged drop was applied on resolution";
    EXPECT_FALSE(store->resolveRef(ns, "y").has_value()) << "the next mutation committed normally afterward";
}

/// Wedge tail-counter accounting across the three states (xhigh review, item F): an UNRESOLVED wedge
/// applied nothing, so it must NOT bump the applied-above-snapshot tail counters; a RESOLVED wedge is a
/// commit like any other and MUST bump them (exactly once) alongside the ordinary commit that resolves
/// it; and the resolution must fold its applied overlay in place (no residual committed overlay). Under
/// the default 256-log / 1 MiB snapshot thresholds this handful of txns never triggers a publish, so the
/// tail counter is a stable running count.
TEST(CASRefWriterAppendLane, WedgeResolutionJoinsTailCountersAndFoldsOverlay)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/wedge_tail"};
    publishEmptyPart(store, ns, "x");
    publishEmptyPart(store, ns, "y");

    const size_t tail_after_setup = store->tailSinceSnapshotCountForTest(ns);

    /// Wedge the lane: every attempt of the log create is unresolved, so the call gives up at its own
    /// retry window having sent something.
    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns, "x"); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    ASSERT_TRUE(store->resolveRef(ns, "x").has_value()) << "not applied while merely wedged";
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), tail_after_setup)
        << "an UNRESOLVED wedge applied nothing and must not join the tail counters";

    /// The wedged PUT actually landed server-side; a later mutation resolves the wedge (applying drop x)
    /// before committing its own drop y.
    backend->materializePendingDelayedWrite();
    EXPECT_NO_THROW(store->dropRef(ns, "y"));

    EXPECT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_FALSE(store->resolveRef(ns, "x").has_value()) << "the wedged drop was applied on resolution";
    EXPECT_FALSE(store->resolveRef(ns, "y").has_value());
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), tail_after_setup + 2)
        << "the RESOLVED wedge (drop x) and the ordinary commit (drop y) must each bump the tail once";
    EXPECT_EQ(store->committedOverlayEntriesForTest(ns), 0u)
        << "both the wedge resolution and the ordinary commit fold their overlay in place at install";
}

/// `Pool::wedgedRefLaneCount()` (the accessor `CasGcScheduler::gcHealth()` reads for
/// `system.cas_disks.namespaces_wedged`) must count EXACTLY the tables with a live
/// wedge -- neither a cached-but-healthy table nor an unrelated table's own successful mutation may move
/// it, and it must track the wedge's full lifecycle (0 -> 1 -> 0), not just a one-shot snapshot.
TEST(CASRefWriterAppendLane, WedgedRefLaneCountTracksExactlyTheWedgedTableThroughItsLifecycle)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns_a{"srv1/wedge_count_a"};
    const RootNamespace ns_b{"srv1/wedge_count_b"};
    publishEmptyPart(store, ns_a, "x");
    publishEmptyPart(store, ns_a, "y");
    publishEmptyPart(store, ns_b, "p");
    ASSERT_EQ(store->wedgedRefLaneCount(), 0u) << "both tables cached and healthy before the fault";

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns_a)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns_a, "x"); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns_a));
    EXPECT_EQ(store->wedgedRefLaneCount(), 1u);

    /// ns_b's own mutation succeeds and must not be swept into the count.
    EXPECT_NO_THROW(store->dropRef(ns_b, "p"));
    EXPECT_EQ(store->wedgedRefLaneCount(), 1u) << "an unrelated table's successful mutation must not move the count";

    /// The earlier request eventually lands server-side; resolving ns_a's wedge on its next mutation
    /// drops the count back to zero.
    backend->materializePendingDelayedWrite();
    EXPECT_NO_THROW(store->dropRef(ns_a, "y"));
    EXPECT_FALSE(store->refLaneWedgedForTest(ns_a));
    EXPECT_EQ(store->wedgedRefLaneCount(), 0u);
}

/// `Pool::localState` (behind `system.cas_disks.namespaces_wedged`) counts a wedged table without any GC
/// scheduler: a pool has none, so the count cannot depend on one.
TEST(CASRefWriterAppendLane, LocalStateCountsAWedgedTable)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/local_state_wedge"};
    publishEmptyPart(store, ns, "x");
    publishEmptyPart(store, ns, "y");
    ASSERT_EQ(store->localState().wedged_namespaces, 0u);

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns, "x"); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    EXPECT_EQ(store->localState().wedged_namespaces, 1u);

    backend->materializePendingDelayedWrite();
    EXPECT_NO_THROW(store->dropRef(ns, "y"));
    EXPECT_EQ(store->localState().wedged_namespaces, 0u);
}

/// ===================================================================================
/// I1: a CORRUPTED_DATA from the retry controller (resolve-before-reissue observed a DIFFERENT object at
/// the exact key) must be surfaced LOUDLY to the caller and never hang the table's append queue. The
/// unfixed code let the throw propagate through the leader loop with `leader_active` still true, so every
/// queued and future caller for that table blocked forever in `cv.wait`.
/// ===================================================================================

/// Append-site CORRUPTED_DATA: the offending caller gets the error, the lane is NOT wedged (a proven
/// different-object conflict is conclusive, not uncertain), and no caller HANGS -- the queue's leader
/// bookkeeping is restored, proven by a bounded wait on both a same-table and an independent-table
/// append.
///
/// The reaction is now the mount's, not the table's: a foreign object at a key that
/// mount-lease exclusivity says is exclusively ours contradicts the exclusivity itself, so the append
/// site routes through `reportImpossibleInterference` exactly as the wedge-resolve site does -- fence
/// closed, remount scheduled. The fence is released only after remount, so there are two separate scopes to keep straight, and this test
/// pins both:
///   the FENCE is mount-wide -- while it is closed EVERY lane is refused, including untouched ones;
///   the DAMAGE is per-namespace -- a real remount replaces both immutable runtimes, then recovery of
///   the damaged stream still refuses while the unrelated table commits normally.
TEST(CASRefWriterAppendLane, I1AppendCorruptionSurfacesAndFencesTheMountForRemount)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/i1_append"};
    const RootNamespace other{"srv1/i1_other"};
    publishEmptyPart(store, ns, "x");
    publishEmptyPart(store, other, "z");

    /// The next `_log` PUT for `ns` has a foreign different object land at its key; resolve-before-reissue
    /// then observes the mismatch and raises CORRUPTED_DATA.
    backend->corrupt_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    backend->corrupt_count = 1;

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->dropRef(ns, "x"); });
    EXPECT_FALSE(store->refLaneWedgedForTest(ns)) << "a proven different-object conflict must not wedge the lane";
    EXPECT_EQ(store->laneStateForTest(ns), RefLaneState::Faulted);
    EXPECT_FALSE(store->mayMutate()) << "the impossible-interference reaction must fence this mount closed";
    EXPECT_EQ(store->scheduleRemountCallCountForTest(), 1u)
        << "the append site must schedule the remount that re-derives this table from the durable log";

    /// Mount-wide while fenced -- and, crucially, PROMPT: a real cv hang would time out this wait, which
    /// is the regression this test was written for.
    auto fenced = std::async(std::launch::async, [&] { store->dropRef(other, "z"); });
    ASSERT_EQ(fenced.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the independent-table append hung -- the queue's leader bookkeeping was not restored";
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { fenced.get(); });

    /// Drive the scheduled production recovery boundary. A direct fence re-arm is intentionally NOT a
    /// substitute anymore: immutable runtimes retain the generation that admitted them and cannot be
    /// rebound to the new one.
    const String mount_key = layout.mountKey("test");
    const auto mount = readOf(backend, mount_key);
    ASSERT_TRUE(mount);
    MountLease fenced_mount = decodeMountLease(mount->bytes);
    fenced_mount.gc_fenced = true;
    fenced_mount.seq += 1;
    {
        CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
        CasOperation op = requests.admit();
        ASSERT_TRUE(std::holds_alternative<Committed>(op.replace(mount_key, encodeMountLease(fenced_mount), mount->etag, Retry::standard())));
    }
    ASSERT_TRUE(store->tryRemountOnce());

    auto same = std::async(std::launch::async, [&] { store->dropRef(ns, "x"); });
    ASSERT_EQ(same.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the same-table append hung -- the queue's leader bookkeeping was not restored";
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { same.get(); });

    auto indep = std::async(std::launch::async, [&] { store->dropRef(other, "z"); });
    ASSERT_EQ(indep.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    indep.get();
    EXPECT_FALSE(store->resolveRef(other, "z").has_value())
        << "an unrelated table's stream is independent and must be entirely unaffected by the damage";
}

/// Wedge-resolve-site foreign interference: a wedged lane whose key a foreign writer overwrote must
/// surface the anomaly to the triggering caller and fault the lane, without hanging.
/// rev.6 Task 11 (spec §anomaly-policy): under the mount-lease exclusivity model this is no longer a
/// possible protocol outcome (the wedged key is exclusively ours) -- it routes through
/// `reportImpossibleInterference`, which fences the mount and schedules a remount.
///
/// It surfaces as `CORRUPTED_DATA`. It was `LOGICAL_ERROR` between rev.6 and the every-attempt rule,
/// and that had a cost this test used to carry: `LOGICAL_ERROR` ABORTS the process in debug/sanitizer
/// builds, so the whole test had to be release-only with a death-test twin standing in elsewhere.
/// Storage-controlled input must never be able to abort the server, so the arm now reports the
/// occupant for what it is -- corruption -- and one test covers every build.
TEST(CASRefWriterAppendLane, I1WedgeResolveCorruptionSurfacesAndFaultsLane)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/i1_wedge"};
    publishEmptyPart(store, ns, "x");
    publishEmptyPart(store, ns, "y");

    /// Wedge the lane: every attempt of the log create is unresolved and nothing lands.
    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns, "x"); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));

    /// A foreign writer lands a DIFFERENT object at the exact wedged key; the next append's wedge resolve
    /// observes the mismatch and must raise `CORRUPTED_DATA` to that caller while faulting the lane.
    const String wedged_key = store->wedgedKeyForTest(ns);
    ASSERT_FALSE(wedged_key.empty());
    ASSERT_TRUE(createRaw(backend, wedged_key, "a-different-object"));

    auto fut = std::async(std::launch::async, [&]
    {
        expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->dropRef(ns, "y"); });
    });
    ASSERT_EQ(fut.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the wedge-resolve anomaly hung the queue instead of surfacing to the caller";
    fut.get();
    EXPECT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_EQ(store->laneStateForTest(ns), RefLaneState::Faulted)
        << "foreign interference is a terminal lane verdict";

    /// The queue's leader bookkeeping was restored, so a SUBSEQUENT same-table caller does not hang: it
    /// observes the terminal state and returns promptly (a real cv hang would time out this bounded
    /// wait). This is the leg the unfixed code left blocked forever.
    auto fut2 = std::async(std::launch::async, [&]
    {
        try
        {
            store->dropRef(ns, "y");
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
            /// The anomaly is expected here; this future only verifies that the caller does not hang.
        }
    });
    ASSERT_EQ(fut2.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "a later same-table append hung -- the leader bookkeeping was not restored after the anomaly";
    fut2.get();
}

/// ===================================================================================
/// rev.6 Task 11: wedge hard contract + anomaly policy (spec §anomaly-policy)
/// ===================================================================================

/// Foreign bytes at a wedge key (see `I1WedgeResolveCorruptionSurfacesAndFaultsLane` above for the
/// hang-freedom coverage) must ALSO trip the local write fence closed and audit a `ForeignInterference`
/// event -- the full anomaly-policy reaction, not just the throw. It runs in every build now that the
/// arm reports `CORRUPTED_DATA` instead of the process-aborting `LOGICAL_ERROR`; the death twin that
/// used to stand in for debug/sanitizer builds went with it.
TEST(CASAnomalyPolicy, ForeignBytesAtWedgeKeyTripFenceAndRemount)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<SharedEventLog>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/anomaly_wedge"};
    publishEmptyPart(store, ns, "x");
    publishEmptyPart(store, ns, "y");

    store->setEventSink([seen](const CasEvent & e)
    {
        seen->push(e);
    });

    /// Wedge the lane: every attempt of the log create is unresolved and nothing lands.
    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns, "x"); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    ASSERT_TRUE(store->mayMutate()) << "the fence must not be tripped yet -- only an ordinary Unresolved wedge so far";
    ASSERT_EQ(store->scheduleRemountCallCountForTest(), 0u) << "no remount must have been scheduled yet by the ordinary wedge alone";

    /// Out-of-band, a foreign writer lands DIFFERENT bytes at the exact wedged key.
    const String wedged_key = store->wedgedKeyForTest(ns);
    ASSERT_FALSE(wedged_key.empty());
    ASSERT_TRUE(createRaw(backend, wedged_key, "a-different-object"));

    /// The next append's wedge resolve observes the mismatch: CORRUPTED_DATA, the fence trips closed,
    /// and a ForeignInterference event is audited.
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->dropRef(ns, "y"); });

    EXPECT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_EQ(store->laneStateForTest(ns), RefLaneState::Faulted)
        << "foreign interference must fault the lane";
    EXPECT_FALSE(store->mayMutate()) << "the local write fence must trip closed on the anomaly";
    /// Positively pins that `reportImpossibleInterference` called `scheduleRemount` (not just
    /// `tripMountLost`, which alone already accounts for `mayMutate() == false` above). Counted at
    /// `scheduleRemount`'s own entry regardless of `background_watermark` -- see that accessor's
    /// comment for why this test deliberately does NOT enable `background_watermark` to observe a real
    /// automatic recovery: doing so was tried and makes the store's self-remount attempt race its own
    /// still-live renewer for 30+ seconds per call (confirmed while building this test), which is not
    /// something a fast unit test should be driving.
    EXPECT_EQ(store->scheduleRemountCallCountForTest(), 1u)
        << "reportImpossibleInterference must have called scheduleRemount exactly once";

    const std::vector<CasEvent> detections = seen->typed(CasLogEventType::ForeignInterferenceDetect);
    ASSERT_EQ(detections.size(), 1u) << "the foreign interference must be audited once";
    EXPECT_EQ(detections[0].status, CasEventStatus::Conflict);
    EXPECT_EQ(detections[0].reason, CasReasonCode::None);
    EXPECT_EQ(detections[0].error_code, DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT);
    EXPECT_FALSE(detections[0].error.empty());
    EXPECT_EQ(detections[0].object_key, wedged_key);
    EXPECT_EQ(detections[0].namespace_, ns.string());
    EXPECT_EQ(detections[0].writer_epoch, store->liveWriterEpoch());
}

/// An impossible non-`Ready` state at new-id allocation must refuse before minting an id, fault the
/// lane, and trigger the anomaly policy. The synthetic wedge is injected after the top-of-flush
/// resolver gate, so it represents an internal lifecycle contradiction rather than a normal wedge.
TEST(CASAnomalyPolicy, NonReadyAtNewIdAllocationFaultsAndFailsClosed)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<SharedEventLog>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/wedge_contract"};
    publishEmptyPart(store, ns, "x");

    store->setEventSink([seen](const CasEvent & e)
    {
        seen->push(e);
    });

    store->setRefPreCarveHookForTest([&]
    {
        store->forceWedgeForTest(ns, /*writer_epoch*/ 1, /*ref_sequence*/ 1, "bogus/_log/key", "bogus-bytes");
    });

    /// Ground truth: no NEW `_log` object may appear -- the guard must refuse BEFORE any id is minted
    /// or PUT attempted.
    auto countLogObjects = [&]
    {
        size_t n = 0;
        String cursor;
        for (;;)
        {
            const ListPage page = listForTest(backend, layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)), cursor, 1000);
            for (const ListedKey & lk : page.keys)
            {
                const auto parsed = layout.parseRefObjectKey(lk.key);
                if (parsed && parsed->life_id == DB::Cas::tests::fixture::fixtureLife(ns).incarnation && parsed->kind == RefObjectKind::Log)
                    ++n;
            }
            if (page.next_cursor.empty())
                break;
            cursor = page.next_cursor;
        }
        return n;
    };
    const size_t log_objects_before = countLogObjects();

    ASSERT_TRUE(store->mayMutate()) << "the fence must be armed BEFORE the wedge-contract violation, or the guard would trivially pass for the wrong reason";
    ASSERT_EQ(store->scheduleRemountCallCountForTest(), 0u) << "no remount must have been scheduled yet";

    /// BACKLOG `{#lane-terminal-reported-as-retryable}`: `Faulted` is a TERMINAL lane state, the same
    /// one every OTHER `Faulted` arm in `commitRefChunk` reports as `CORRUPTED_DATA` -- reporting it as
    /// `NETWORK_ERROR`/retry-later would tell the caller a state the lane can never leave on its own is
    /// transient.
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->dropRef(ns, "x"); });

    EXPECT_EQ(countLogObjects(), log_objects_before) << "the release guard must refuse before allocating/PUTting a new _log object";
    EXPECT_EQ(store->laneStateForTest(ns), RefLaneState::Faulted)
        << "the invariant violation must have one explicit terminal state";
    EXPECT_FALSE(store->mayMutate()) << "the local write fence must trip closed on the wedge-contract violation";
    /// See the sibling test's comment on why this checks the call-count seam (never
    /// `background_watermark` plus automatic recovery -- that combination makes the store's self-remount
    /// race its own still-live renewer).
    EXPECT_EQ(store->scheduleRemountCallCountForTest(), 1u)
        << "reportImpossibleInterference must have called scheduleRemount exactly once";

    const std::vector<CasEvent> detections = seen->typed(CasLogEventType::ForeignInterferenceDetect);
    ASSERT_EQ(detections.size(), 1u) << "the foreign interference must be audited once";
    EXPECT_EQ(detections[0].status, CasEventStatus::Conflict);
    EXPECT_EQ(detections[0].reason, CasReasonCode::None);
    EXPECT_EQ(detections[0].error_code, DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT);
    EXPECT_FALSE(detections[0].error.empty());
    EXPECT_EQ(detections[0].object_key, "bogus/_log/key");
    EXPECT_EQ(detections[0].namespace_, ns.string());
    EXPECT_EQ(detections[0].writer_epoch, store->liveWriterEpoch());
}

/// A failed best-effort diagnostic dispatch must not replace the fail-closed exception raised by the
/// mutation that discovered the anomaly, even when preparing the diagnostic log fails too.
TEST(CASAnomalyPolicy, DiagnosticDispatchLoggingCannotReplaceFailClosedException)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.detached_dispatch_fault_for_test = DetachedDispatchFault::ThrowBeforeLaunch;
    config.diagnostic_dispatch_error_hook_for_test
        = [] { throw std::runtime_error("injected: preparing the diagnostic dispatch log failed"); };
    auto store = openPoolWithConfig(backend, std::move(config));
    const RootNamespace ns{"srv1/diagnostic_dispatch_log_failure"};
    publishEmptyPart(store, ns, "x");

    store->setRefPreCarveHookForTest([&]
    {
        store->forceWedgeForTest(ns, /*writer_epoch*/ 1, /*ref_sequence*/ 1, "bogus/_log/key", "bogus-bytes");
    });

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->dropRef(ns, "x"); });
}

/// A write whose attempt landed but whose post-commit admission check failed gives up as a fence loss,
/// not as the generic unresolved give-up: the object may exist, and only the caller's own resolution
/// of the key may say so.
TEST(CASRefWriteContract, PostWriteFenceLossGivesUpAsAFenceLoss)
{
    auto backend = std::make_shared<CountingBackend>();
    bool live = true;
    backend->onWriteCommitted("k", [&live] { live = false; });
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit([&live] { return live; });

    const WriteResult result = op.create("k", "v", Retry::standard());
    const auto * gave_up = std::get_if<GaveUp>(&result);
    ASSERT_TRUE(gave_up != nullptr) << "a post-write fence loss must never be reported as committed";
    EXPECT_EQ(gave_up->why, GaveUp::Why::FenceLost);
}

/// A commit surfaces the incarnation it created -- from the attempt's own response, and equally from a
/// settling read that proves an earlier ambiguous attempt of the SAME call landed -- so an audit
/// emitter keeps the incarnation without a follow-up head.
TEST(CASRefWriteContract, CommittedSurfacesTheIncarnationFromTheWriteAndFromTheSettlingRead)
{
    auto backend = std::make_shared<CountingBackend>();
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);

    CasOperation direct = requests.admit();
    const WriteResult first = direct.create("k1", "v1", Retry::standard());
    const auto * direct_committed = std::get_if<Committed>(&first);
    ASSERT_TRUE(direct_committed != nullptr);
    EXPECT_FALSE(direct_committed->resolved_by_read);
    CasOperation reader = requests.admit();
    const auto observed = reader.head("k1", Retry::standard());
    ASSERT_TRUE(observed.has_value());
    EXPECT_EQ(tokenText(direct_committed->etag), tokenText(observed->etag))
        << "the direct-commit incarnation is the write's own response";

    /// The write of `k2` lands and its response is lost: the settling read proves the commit, and the
    /// incarnation reported is the one that is actually there.
    backend->injectAmbiguousLandedWrite("k2");
    CasOperation resolving = requests.admit();
    const WriteResult second = resolving.create("k2", "v2", Retry::standard());
    const auto * resolved_committed = std::get_if<Committed>(&second);
    ASSERT_TRUE(resolved_committed != nullptr);
    EXPECT_TRUE(resolved_committed->resolved_by_read);
    CasOperation second_reader = requests.admit();
    const auto second_observed = second_reader.head("k2", Retry::standard());
    ASSERT_TRUE(second_observed.has_value());
    EXPECT_EQ(tokenText(resolved_committed->etag), tokenText(second_observed->etag))
        << "the resolve-commit incarnation is the observed one";
}

/// ===================================================================================
/// Task 13: whole-table ref-cache eviction (spec §Byte, Memory, And CPU Budget)
/// ===================================================================================

/// A tiny cache budget forces WHOLE-TABLE eviction: publishing to several tables in turn keeps only the
/// most-recently-touched one resident, and an evicted table re-recovers its exact committed state on the
/// next touch (spec §Startup And Recovery: "Evicting the table drops the entire object; the next access
/// repeats recovery").
TEST(CASRefTableCacheEviction, WholeTableEvictionUnderBudgetReRecovers)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPoolWithConfig(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .ref_table_cache_bytes = 1});
    const RootNamespace ns_a{"srv1/evict_a"};
    const RootNamespace ns_b{"srv1/evict_b"};
    const RootNamespace ns_c{"srv1/evict_c"};

    publishEmptyPart(store, ns_a, "x");
    publishEmptyPart(store, ns_b, "y");
    publishEmptyPart(store, ns_c, "z");

    /// A 1-byte budget is below one table's weight, so each new table evicts the prior idle ones: only
    /// the last-touched table stays resident (the just-recovered table is never evicted).
    EXPECT_EQ(store->refTablesCachedCountForTest(), 1u);
    EXPECT_TRUE(store->refTableCachedForTest(ns_c));
    EXPECT_FALSE(store->refTableCachedForTest(ns_a));
    EXPECT_FALSE(store->refTableCachedForTest(ns_b));

    /// The evicted table re-recovers its exact committed state on next touch.
    const auto resolved = store->resolveRef(ns_a, "x");
    ASSERT_TRUE(resolved.has_value()) << "an evicted table must re-recover its committed ref";
    /// That touch, in turn, evicted the previously-resident table under the same budget.
    EXPECT_TRUE(store->refTableCachedForTest(ns_a));
    EXPECT_FALSE(store->refTableCachedForTest(ns_c));
}

/// A zero budget disables eviction entirely: every touched table stays resident.
TEST(CASRefTableCacheEviction, ZeroBudgetDisablesEviction)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPoolWithConfig(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .ref_table_cache_bytes = 0});
    for (const String & n : {String("srv1/keep_a"), String("srv1/keep_b"), String("srv1/keep_c")})
        publishEmptyPart(store, RootNamespace{n}, "x");
    EXPECT_EQ(store->refTablesCachedCountForTest(), 3u);
}

/// A table with a WEDGED append lane is never evicted, even when idle and over budget: its uncertain
/// in-flight PUT is not reconstructable from the durable objects (spec §Writer-Side Linearization), so
/// re-recovery must not be allowed to drop and re-materialize it (which could re-allocate an id).
TEST(CASRefTableCacheEviction, WedgedTableIsNeverEvicted)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPoolWithConfig(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test",
                   .cas_request_budget = budget, .ref_table_cache_bytes = 1});
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns_w{"srv1/wedged"};
    publishEmptyPart(store, ns_w, "x");

    /// Wedge ns_w's append lane: every attempt of its log create is unresolved, so the call gives up at
    /// its own retry window having sent something.
    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns_w)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns_w, "x"); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns_w));

    /// Pressure the cache with other tables. ns_w is idle and over the 1-byte budget, but its wedged lane
    /// makes it non-evictable, so its wedge state survives (a fresh runtime would report no wedge).
    publishEmptyPart(store, RootNamespace{"srv1/other_a"}, "y");
    publishEmptyPart(store, RootNamespace{"srv1/other_b"}, "z");

    EXPECT_TRUE(store->refTableCachedForTest(ns_w)) << "a wedged table must never be evicted";
    EXPECT_TRUE(store->refLaneWedgedForTest(ns_w)) << "and its wedge state survives";
}

/// ===================================================================================
/// Task 11: snapshot publication (spec §writer-snapshot-publication)
/// ===================================================================================

/// The count threshold fires a background publish covering the whole retained tail; its bytes must
/// equal an INDEPENDENT oracle's replay of the same logs through the published id (cache-replay
/// equivalence), and the retained tail must be fully pruned afterward (spec: "Publication is
/// background and never blocks an append").
TEST(CASRefWriterSnapshotPublish, ThresholdTriggerPublishesCacheReplayEquivalentBytes)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    PoolConfig config;
    config.snapshot_log_count_threshold = 3;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);
    const RootNamespace ns{"srv1/threshold_publish"};

    publishEmptyPart(store, ns, "a");   /// tail: 2 (birth+add, promote)
    publishEmptyPart(store, ns, "b");   /// tail: 3, then 4 (4 > 3 -> dispatches ONE background publish)

    store->waitForSnapshotPublishSettleForTest(ns);

    const auto snap_id = listGreatestSnapshotIdForTest(*backend, layout, ns);
    ASSERT_TRUE(snap_id.has_value()) << "the threshold trigger must have published a snapshot";
    EXPECT_TRUE(store->newestPublishedSnapshotIdForTest(ns) == snap_id);
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), 0u) << "a snapshot covering everything prunes the whole tail";

    const auto got = readOf(backend, layout.refSnapshotKey(DB::Cas::tests::fixture::fixtureLife(ns), *snap_id));
    ASSERT_TRUE(got.has_value());

    /// The independent oracle: replay every `_log/` object directly, ignoring the snapshot entirely.
    const RefTableState oracle = independentFullReplayForTest(*backend, layout, ns, snap_id);
    const String expected_bytes = encodeRefTableSnapshot(snapshotOf(oracle, ns.string()));
    EXPECT_EQ(openObject(FormatId::RefSnapshot, got->bytes), expected_bytes)
        << "published snapshot bytes must equal replay(logs through X)";
}

/// A publisher owns the runtime it captured, not the logical name. If that exact life is deleted and
/// the name is reborn while snapshot bytes are still only local, the old attempt must become inert: in
/// particular it must not recreate the predecessor's `_snap` or `_ckpt` after the GC retired them.
TEST(CASRefWriterSnapshotPublish, CapturedPredecessorCannotPublishAfterSameNameRebirth)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    config.snapshot_log_count_threshold = 1ULL << 40;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/publisher-predecessor-rebirth"};

    publishWithProductionBirth(store, ns, "predecessor");
    const CatalogEntry predecessor = catalogEntryOrThrow(backend, layout, ns);
    const NamespaceLifeId predecessor_life
        = NamespaceLifeId::fromCatalogEntry(ns, predecessor.incarnation);
    const auto predecessor_snapshot
        = listGreatestLogIdForLifeForTest(*backend, layout, predecessor_life);
    ASSERT_TRUE(predecessor_snapshot);

    Gc gc(store, UInt128{105});
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);

    std::mutex mutex;
    std::condition_variable cv;
    bool captured = false;
    bool release = false;
    store->setSnapshotAfterCaptureHookForTest([&]
    {
        std::unique_lock lock(mutex);
        captured = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });

    auto publisher = std::async(std::launch::async, [&]() -> bool
    {
        return store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns);
    });
    SCOPE_EXIT({
        {
            std::lock_guard lock(mutex);
            release = true;
        }
        cv.notify_all();
    });
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(10), [&] { return captured; }));
    }

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(runRegularRoundReclaiming(gc).deferred);
    EXPECT_TRUE(runRegularRoundReclaiming(gc).deferred);
    const RefCatalog after_removal = readCatalogForTest(backend, layout).catalog;
    EXPECT_TRUE(std::none_of(after_removal.entries.begin(), after_removal.entries.end(),
        [&](const CatalogEntry & entry) { return entry.ns == ns; }));

    publishWithProductionBirth(store, ns, "successor");
    const uint64_t successor_runtime = store->refTableRuntimeIdentityForTest(ns);
    const CatalogEntry successor = catalogEntryOrThrow(backend, layout, ns);
    EXPECT_NE(successor.incarnation, predecessor.incarnation);
    const auto predecessor_ckpt_before_resume = readOf(backend, layout.refCkptKey(predecessor_life));
    ASSERT_TRUE(predecessor_ckpt_before_resume)
        << "the removal protocol leaves this checkpoint as janitor-owned predecessor debris";

    {
        std::lock_guard lock(mutex);
        release = true;
    }
    cv.notify_all();
    ASSERT_EQ(publisher.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(publisher.get());
    store->setSnapshotAfterCaptureHookForTest(nullptr);

    EXPECT_FALSE(readOf(backend, layout.refSnapshotKey(predecessor_life, *predecessor_snapshot)))
        << "a stale publisher recreated the retired predecessor snapshot";
    const auto predecessor_ckpt_after_resume = readOf(backend, layout.refCkptKey(predecessor_life));
    ASSERT_TRUE(predecessor_ckpt_after_resume);
    EXPECT_EQ(tokenText(predecessor_ckpt_after_resume->etag), tokenText(predecessor_ckpt_before_resume->etag))
        << "a stale publisher replaced the retired predecessor checkpoint";
    EXPECT_EQ(predecessor_ckpt_after_resume->bytes, predecessor_ckpt_before_resume->bytes)
        << "a stale publisher changed the retired predecessor checkpoint";
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), successor_runtime);
    EXPECT_TRUE(store->resolveRef(ns, "successor"));
}

/// The runtime admission check belongs inside every retrying `_ckpt` CAS attempt, not merely before
/// calling the checkpoint helper. Retirement in the body-PUT/checkpoint gap leaves the already-written
/// snapshot as harmless debris but must not advance or recreate the predecessor checkpoint.
TEST(CASRefWriterSnapshotPublish, RetiredPredecessorCannotAdvanceCkptAfterSnapshotPut)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    config.snapshot_log_count_threshold = 1ULL << 40;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/publisher-predecessor-ckpt-race"};

    publishWithProductionBirth(store, ns, "predecessor");
    const CatalogEntry predecessor = catalogEntryOrThrow(backend, layout, ns);
    const NamespaceLifeId predecessor_life
        = NamespaceLifeId::fromCatalogEntry(ns, predecessor.incarnation);
    const auto candidate_id = listGreatestLogIdForLifeForTest(*backend, layout, predecessor_life);
    ASSERT_TRUE(candidate_id);

    Gc gc(store, UInt128{106});
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);

    std::mutex mutex;
    std::condition_variable cv;
    bool before_ckpt_cas = false;
    bool release = false;
    store->setSnapshotBeforeCkptCasHookForTest([&]
    {
        std::unique_lock lock(mutex);
        before_ckpt_cas = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });

    auto publisher = std::async(std::launch::async, [&]() -> bool
    {
        return store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns);
    });
    SCOPE_EXIT({
        {
            std::lock_guard lock(mutex);
            release = true;
        }
        cv.notify_all();
    });
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(10), [&] { return before_ckpt_cas; }));
    }
    EXPECT_TRUE(readOf(backend, layout.refSnapshotKey(predecessor_life, *candidate_id)))
        << "the hook must run after the snapshot body PUT and immediately before `_ckpt` admission";

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(runRegularRoundReclaiming(gc).deferred);
    EXPECT_TRUE(runRegularRoundReclaiming(gc).deferred);
    const RefCatalog after_removal = readCatalogForTest(backend, layout).catalog;
    EXPECT_TRUE(std::none_of(after_removal.entries.begin(), after_removal.entries.end(),
        [&](const CatalogEntry & entry) { return entry.ns == ns; }));

    publishWithProductionBirth(store, ns, "successor");
    const uint64_t successor_runtime = store->refTableRuntimeIdentityForTest(ns);
    const CatalogEntry successor = catalogEntryOrThrow(backend, layout, ns);
    EXPECT_NE(successor.incarnation, predecessor.incarnation);
    const auto predecessor_ckpt_before_resume = readOf(backend, layout.refCkptKey(predecessor_life));
    ASSERT_TRUE(predecessor_ckpt_before_resume);

    {
        std::lock_guard lock(mutex);
        release = true;
    }
    cv.notify_all();
    ASSERT_EQ(publisher.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(publisher.get());
    store->setSnapshotBeforeCkptCasHookForTest(nullptr);

    const auto predecessor_ckpt_after_resume = readOf(backend, layout.refCkptKey(predecessor_life));
    ASSERT_TRUE(predecessor_ckpt_after_resume);
    EXPECT_EQ(tokenText(predecessor_ckpt_after_resume->etag), tokenText(predecessor_ckpt_before_resume->etag));
    EXPECT_EQ(predecessor_ckpt_after_resume->bytes, predecessor_ckpt_before_resume->bytes);
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), successor_runtime);
    EXPECT_TRUE(store->resolveRef(ns, "successor"));
}

/// A read that already owns the predecessor runtime does not consult the name slot again after a
/// same-name successor is published. Because removal applies the terminal state before retirement, a
/// reader paused immediately before its state lock resumes with `NotFound`, never successor data.
TEST(CASRefWriterRuntimeIdentity, CapturedReaderCannotRetargetSameNameSuccessor)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    config.snapshot_log_count_threshold = 1ULL << 40;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/captured-reader-rebirth"};

    publishWithProductionBirth(store, ns, "shared");
    ASSERT_TRUE(store->resolveRef(ns, "shared"));
    const CatalogEntry predecessor = catalogEntryOrThrow(backend, layout, ns);
    Gc gc(store, UInt128{107});
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);

    std::mutex mutex;
    std::condition_variable cv;
    bool captured = false;
    bool release = false;
    store->setReadBeforeStateLockHookForTest([&]
    {
        std::unique_lock lock(mutex);
        if (captured)
            return;
        captured = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });
    auto reader = std::async(std::launch::async, [&]
    {
        return store->resolveRef(ns, "shared");
    });
    SCOPE_EXIT({
        {
            std::lock_guard lock(mutex);
            release = true;
        }
        cv.notify_all();
    });
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(10), [&] { return captured; }));
    }

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(runRegularRoundReclaiming(gc).deferred);
    EXPECT_TRUE(runRegularRoundReclaiming(gc).deferred);
    publishWithProductionBirth(store, ns, "shared");
    const CatalogEntry successor = catalogEntryOrThrow(backend, layout, ns);
    EXPECT_NE(successor.incarnation, predecessor.incarnation);
    const uint64_t successor_runtime = store->refTableRuntimeIdentityForTest(ns);
    const auto successor_ref = store->resolveRef(ns, "shared");
    ASSERT_TRUE(successor_ref);

    {
        std::lock_guard lock(mutex);
        release = true;
    }
    cv.notify_all();
    ASSERT_EQ(reader.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(reader.get()) << "the captured predecessor reader retargeted through the name slot";
    store->setReadBeforeStateLockHookForTest(nullptr);

    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), successor_runtime);
    const auto successor_after = store->resolveRef(ns, "shared");
    ASSERT_TRUE(successor_after);
    EXPECT_EQ(successor_after->manifest_id.ref, successor_ref->manifest_id.ref);
}

/// Ordinary append admission also owns the runtime it captured. If removal and rebirth complete before
/// enqueue, the predecessor's closed lane returns retry-later; it cannot enqueue into or mutate the
/// successor even when the successor deliberately reuses the same logical ref name.
TEST(CASRefWriterRuntimeIdentity, CapturedAppendCannotEnqueueIntoSameNameSuccessor)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    config.snapshot_log_count_threshold = 1ULL << 40;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/captured-append-rebirth"};

    publishWithProductionBirth(store, ns, "shared");
    const CatalogEntry predecessor = catalogEntryOrThrow(backend, layout, ns);
    Gc gc(store, UInt128{108});
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);

    std::mutex mutex;
    std::condition_variable cv;
    bool captured = false;
    bool release = false;
    store->setAppendAfterRuntimeCaptureHookForTest([&]
    {
        std::unique_lock lock(mutex);
        if (captured)
            return;
        captured = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    });
    auto append = std::async(std::launch::async, [&]
    {
        store->dropRef(ns, "shared");
    });
    SCOPE_EXIT({
        {
            std::lock_guard lock(mutex);
            release = true;
        }
        cv.notify_all();
    });
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(10), [&] { return captured; }));
    }

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(runRegularRoundReclaiming(gc).deferred);
    EXPECT_TRUE(runRegularRoundReclaiming(gc).deferred);
    publishWithProductionBirth(store, ns, "shared");
    const CatalogEntry successor = catalogEntryOrThrow(backend, layout, ns);
    EXPECT_NE(successor.incarnation, predecessor.incarnation);
    const uint64_t successor_runtime = store->refTableRuntimeIdentityForTest(ns);
    const auto successor_ref = store->resolveRef(ns, "shared");
    ASSERT_TRUE(successor_ref);

    {
        std::lock_guard lock(mutex);
        release = true;
    }
    cv.notify_all();
    ASSERT_EQ(append.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { append.get(); });
    store->setAppendAfterRuntimeCaptureHookForTest(nullptr);

    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), successor_runtime);
    const auto successor_after = store->resolveRef(ns, "shared");
    ASSERT_TRUE(successor_after);
    EXPECT_EQ(successor_after->manifest_id.ref, successor_ref->manifest_id.ref);
}

/// Exact retirement is pointer/key scoped. A delayed notification for the predecessor may arrive after
/// its same-name successor is already attached; it must not erase or poison that successor slot.
TEST(CASRefWriterRuntimeIdentity, LatePredecessorInvalidationLeavesSuccessorAttached)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/late-predecessor-invalidation"};

    publishWithProductionBirth(store, ns, "predecessor");
    const CatalogEntry predecessor = catalogEntryOrThrow(backend, layout, ns);
    const NamespaceLifeId predecessor_life
        = NamespaceLifeId::fromCatalogEntry(ns, predecessor.incarnation);
    Gc gc(store, UInt128{109});
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);
    store->dropNamespace(ns);
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);
    ASSERT_TRUE(runRegularRoundReclaiming(gc).deferred);

    publishWithProductionBirth(store, ns, "successor");
    const CatalogEntry successor = catalogEntryOrThrow(backend, layout, ns);
    ASSERT_NE(successor.incarnation, predecessor.incarnation);
    const NamespaceLifeId successor_life
        = NamespaceLifeId::fromCatalogEntry(ns, successor.incarnation);
    const uint64_t successor_runtime = store->refTableRuntimeIdentityForTest(ns);
    const auto successor_ref = store->resolveRef(ns, "successor");
    ASSERT_TRUE(successor_ref);

    store->invalidateRemovedCatalogLife(predecessor_life);

    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), successor_runtime);
    EXPECT_EQ(store->refTableLifeForTest(ns), successor_life);
    const auto successor_after = store->resolveRef(ns, "successor");
    ASSERT_TRUE(successor_after);
    EXPECT_EQ(successor_after->manifest_id.ref, successor_ref->manifest_id.ref);
}

TEST(CASRefWriterSnapshotPublish, GenerationThreeBodyHasTwoFields)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/gen3_two_fields"};
    publishEmptyPart(store, ns, "a");
    publishEmptyPart(store, ns, "b");
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const String ckpt_key = store->layout().refCkptKey(life);
    const std::optional<RefTxnId> candidate = listGreatestLogIdForLifeForTest(*backend, store->layout(), life);
    ASSERT_TRUE(candidate);
    const uint64_t total = totalRequests(*backend);
    backend->clearRequestJournal();

    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));

    EXPECT_EQ(totalRequests(*backend) - total, 3u);
    const std::vector<String> journal = backend->requestJournal();
    ASSERT_EQ(journal.size(), 3u);
    EXPECT_EQ(journal[0], "PUT " + store->layout().refSnapshotKey(life, *candidate));
    EXPECT_EQ(journal[1], "GET " + ckpt_key);
    EXPECT_EQ(journal[2], "CAS " + ckpt_key);

    const auto durable = readCkptForTest(backend, store->layout(), life);
    ASSERT_TRUE(durable);
    EXPECT_EQ(durable->ckpt.generation, 3u);
    EXPECT_TRUE(durable->ckpt.life_epoch.has_value());
    EXPECT_EQ(durable->ckpt.checkpoint_snapshot_id, candidate);
    EXPECT_EQ(durable->ckpt.committed_through, std::nullopt);
    EXPECT_EQ(durable->ckpt.last_epoch_seal, std::nullopt);
}

TEST(CASRefWriterSnapshotPublish, RepublishAfterAStopBeforeTheCkptPublishMeetsIdenticalBytes)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/republish_identical"};
    publishEmptyPart(store, ns, "a");
    publishEmptyPart(store, ns, "b");
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const std::optional<RefTxnId> candidate = listGreatestLogIdForLifeForTest(*backend, store->layout(), life);
    ASSERT_TRUE(candidate);
    const String snap_key = store->layout().refSnapshotKey(life, *candidate);

    store->setSnapshotBeforeCkptCasHookForTest([] { throw std::runtime_error("injected stop before the _ckpt publish"); });
    EXPECT_ANY_THROW(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    store->setSnapshotBeforeCkptCasHookForTest(nullptr);

    ASSERT_TRUE(readOf(backend, snap_key));
    const auto stopped = readCkptForTest(backend, store->layout(), life);
    ASSERT_TRUE(stopped);
    EXPECT_EQ(stopped->ckpt.checkpoint_snapshot_id, std::nullopt);
    EXPECT_NE(store->newestPublishedSnapshotIdForTest(ns), candidate);

    const uint64_t snap_writes = backend->writeCount(snap_key);
    const String snap_bytes = readOf(backend, snap_key)->bytes;
    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    EXPECT_EQ(backend->writeCount(snap_key), snap_writes + 1) << "one refused create of the identical body";
    EXPECT_EQ(readOf(backend, snap_key)->bytes, snap_bytes);
    const auto published = readCkptForTest(backend, store->layout(), life);
    ASSERT_TRUE(published);
    EXPECT_EQ(published->ckpt.checkpoint_snapshot_id, candidate);
    EXPECT_EQ(store->newestPublishedSnapshotIdForTest(ns), candidate);
}

/// A candidate below the durable snapshot is nothing to publish: no not-advanced count, no backoff, no adoption.
TEST(CASRefWriterSnapshotPublish, CandidateOlderThanTheDurableSnapshotIsDropped)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.snapshot_log_count_threshold = 1ULL << 40;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/older_candidate"};
    publishEmptyPart(store, ns, "a");
    publishEmptyPart(store, ns, "b");
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, layout, ns).value();
    const std::optional<RefTxnId> candidate = listGreatestLogIdForLifeForTest(*backend, layout, life);
    ASSERT_TRUE(candidate);
    const RefTxnId newer{candidate->writer_epoch, candidate->ref_sequence + 1};
    const std::optional<RefTxnId> base_before = store->newestPublishedSnapshotIdForTest(ns);

    /// Stands in for an overlapping publish of a newer candidate that advanced `_ckpt` first.
    bool hook_fired = false;
    store->setSnapshotBeforeCkptCasHookForTest([&]
    {
        const auto durable = readCkptForTest(backend, layout, life);
        ASSERT_TRUE(durable);
        RefCkpt advanced = durable->ckpt;
        advanced.checkpoint_snapshot_id = newer;
        ASSERT_TRUE(replaceForTest(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(advanced, 3), durable->etag));
        hook_fired = true;
    });
    const auto not_advanced_before = global_counters[ProfileEvents::CASRefCheckpointNotAdvanced];
    const uint64_t backoff_before = store->snapshotPublishBackoffMsForTest(ns);
    EXPECT_FALSE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    store->setSnapshotBeforeCkptCasHookForTest(nullptr);

    ASSERT_TRUE(hook_fired);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefCheckpointNotAdvanced], not_advanced_before);
    EXPECT_EQ(store->snapshotPublishBackoffMsForTest(ns), backoff_before);
    EXPECT_EQ(store->newestPublishedSnapshotIdForTest(ns), base_before);
    const auto durable_after = readCkptForTest(backend, layout, life);
    ASSERT_TRUE(durable_after);
    EXPECT_EQ(durable_after->ckpt.checkpoint_snapshot_id, newer);
}

/// A threshold snapshot publish counts its snapshot PUT bytes.
TEST(CASRefWriterSnapshotPublish, PublishIncrementsSnapshotCounters)
{
    using ProfileEvents::global_counters;
    const auto bytes_before = global_counters[ProfileEvents::CASRefSnapshotPutBytes];

    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    PoolConfig config;
    config.snapshot_log_count_threshold = 3;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);
    const RootNamespace ns{"srv1/counter_publish"};

    publishEmptyPart(store, ns, "a");
    publishEmptyPart(store, ns, "b");
    store->waitForSnapshotPublishSettleForTest(ns);

    ASSERT_TRUE(listGreatestSnapshotIdForTest(*backend, layout, ns).has_value())
        << "the threshold trigger must have published a snapshot";
    EXPECT_GT(global_counters[ProfileEvents::CASRefSnapshotPutBytes], bytes_before);
}

/// A fresh mount that recovers a large PRE-EXISTING tail (left by a predecessor whose own thresholds
/// never fired) retains that tail as trigger debt. Recovery ends at a terminal epoch seal, which is not
/// snapshot-serializable; one ordinary successor makes the inherited over-threshold tail publishable.
/// The single successor alone is below the threshold, so the dispatch still proves the mount-time tail
/// was retained rather than forgotten during recovery.
TEST(CASRefWriterSnapshotPublish, MountTimeRecoveredLargeTailPublishesAfterOrdinarySuccessor)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/mount_time_publish"};

    {
        /// Predecessor: default (high) thresholds, so nothing publishes yet. 3 parts -> 6 tail entries.
        auto predecessor = openPool(backend);
        publishEmptyPart(predecessor, ns, "a");
        publishEmptyPart(predecessor, ns, "b");
        publishEmptyPart(predecessor, ns, "c");
    }   /// mount released; the tail is durable but nothing has published it

    PoolConfig config;
    config.snapshot_log_count_threshold = 3;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto successor = openPoolWithConfig(backend, config);

    /// A mere read triggers recovery. The recovered tail is already above threshold, but its greatest
    /// applied record is the terminal seal, so there is deliberately no snapshot candidate yet.
    EXPECT_EQ(successor->listRefs(ns).size(), 3u);
    successor->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_GT(successor->tailSinceSnapshotCountForTest(ns), config.snapshot_log_count_threshold)
        << "the mount must retain the predecessor's large uncovered tail";
    EXPECT_FALSE(listGreatestSnapshotIdForTest(*backend, layout, ns).has_value())
        << "a terminal recovery seal is not snapshot-serializable";

    /// One ordinary transaction above the seal reopens the candidate. It cannot cross the threshold
    /// by itself; publication therefore depends on the recovered mount-time tail asserted above.
    successor->dropRef(ns, "c");
    successor->waitForSnapshotPublishSettleForTest(ns);

    const auto snap_id = listGreatestSnapshotIdForTest(*backend, layout, ns);
    ASSERT_TRUE(snap_id.has_value())
        << "the ordinary successor must make the inherited mount-time tail publishable";
    EXPECT_EQ(successor->tailSinceSnapshotCountForTest(ns), 0u);

    const auto got = readOf(backend, layout.refSnapshotKey(DB::Cas::tests::fixture::fixtureLife(ns), *snap_id));
    ASSERT_TRUE(got.has_value());
    const RefTableState oracle = independentFullReplayForTest(*backend, layout, ns, snap_id);
    EXPECT_EQ(openObject(FormatId::RefSnapshot, got->bytes), encodeRefTableSnapshot(snapshotOf(oracle, ns.string())));
}

/// ===================================================================================
/// rev.6 Task 10 (spec §publish-from-live): the grace-window machinery
/// (`snapshot_min_log_age_ms`, the tail-replay-from-`snapshot_base_state` copy-once path,
/// `CasRefLatePredecessorObserved`) is DELETED. The Task 8 recovery-seal plus the Task 6
/// recovery seal already makes a late-arriving predecessor write born-covered for every
/// observer by the time this writer could ever see it, so a young committed txn has nothing left to
/// wait out -- it is immediately publish-eligible, with no time manipulation anywhere below.
/// ===================================================================================

/// A just-committed txn is covered by a publish forced immediately afterward -- no fake clock, no
/// aging, no waiting: the OLD grace-window code would have published nothing here at all.
TEST(CASRefWriterPublishFromLive, YoungTxnIsCoveredImmediately)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/publish_from_live_young"};
    auto store = openPool(backend);

    /// Setup: birth the namespace and add a precommit (not the txn under test).
    auto build = startBuildFor(store, ns, "a");
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, "a", id);

    /// The ONE committed txn under test.
    build->promote(ns, "a", build->buildId(), id);

    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns))
        << "publish-from-live: a just-committed txn is immediately coverable, with no grace window";
    const auto snap_id = listGreatestSnapshotIdForTest(*backend, layout, ns);
    ASSERT_TRUE(snap_id.has_value());
    const auto got = readOf(backend, layout.refSnapshotKey(DB::Cas::tests::fixture::fixtureLife(ns), *snap_id));
    ASSERT_TRUE(got.has_value());
    const RefTableSnapshot snap = decodeRefTableSnapshot(openObject(FormatId::RefSnapshot, got->bytes), ns.string(), *snap_id);
    ASSERT_EQ(snap.committed.size(), 1u);
    EXPECT_EQ(snap.committed.front().ref_name, "a")
        << "the published snapshot body contains the just-promoted row";
}

/// The count trigger fires purely off the tail counters -- no aging involved -- even under a boot
/// clock that never advances (the old code REQUIRED aging past `snapshot_min_log_age_ms` to fire).
TEST(CASRefWriterSnapshotPublish, TriggerFiresOnCountAboveThresholdWithoutAging)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/publish_from_live_trigger"};
    uint64_t fake_now = 1'000'000;   /// frozen: never advances

    PoolConfig config;
    config.snapshot_log_count_threshold = 3;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    /// Captured by value: the value never changes, and the Pool can outlive this stack frame (a
    /// background publish holds `shared_from_this()`), so a by-reference capture of `fake_now` would
    /// dangle once the frame returns.
    config.boot_ms_fn = [fake_now] { return fake_now; };
    config.mount_lease_ttl_ms = std::chrono::milliseconds(10'000'000);
    auto store = openPoolWithConfig(backend, config);

    const auto before = global_counters[ProfileEvents::CASRefSnapshotPublishDispatched];
    publishEmptyPart(store, ns, "a");   /// tail: 2
    publishEmptyPart(store, ns, "b");   /// tail: 4 > 3 -> dispatches, clock frozen throughout
    store->waitForSnapshotPublishSettleForTest(ns);

    EXPECT_GT(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], before)
        << "the count trigger must fire without any aging, even under a frozen clock";
}

/// Adoption subtracts EXACTLY the counters captured at copy time, not whatever the counters read at
/// adoption time: while a publish's PUT is in flight (captured count/bytes fixed), more commits land
/// on the live counters. After adoption, the counters must equal precisely the amount appended AFTER
/// the copy -- not zero (would drop the new txns from the next publish trigger) and not negative/
/// wrapped (an unsigned underflow).
TEST(CASRefWriterSnapshotPublish, AdoptionSubtractsCapturedCountersUnderConcurrentAppends)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/publish_from_live_adoption"};
    auto store = openPool(backend);

    publishEmptyPart(store, ns, "a");
    ASSERT_EQ(store->tailSinceSnapshotCountForTest(ns), 2u);

    backend->armPutBlock("_snap/");
    std::thread publisher([&] { store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns); });
    /// the candidate (count=2) is captured; the PUT is now in flight, no lock held
    ASSERT_TRUE(backend->awaitBlockEntered()) << "no create-shaped write reached the armed block within 20s";

    publishEmptyPart(store, ns, "b");   /// +2 more commits land WHILE the publish's PUT is in flight
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), 4u);

    backend->releaseBlock();
    publisher.join();

    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), 2u)
        << "adoption must subtract only the CAPTURED count (2), leaving exactly the 2 txns appended "
           "after the copy";
}

/// Publication must never block a concurrent append on the SAME table (spec: "Publication is
/// background and never blocks an append"): while a dispatched background publish is stuck mid-PUT, an
/// ordinary mutation on the table must still complete promptly (a real deadlock would hang this test).
TEST(CASRefWriterSnapshotPublish, PublicationNeverBlocksConcurrentAppend)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/publish_no_block"};
    PoolConfig config;
    config.snapshot_log_count_threshold = 3;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);

    backend->armPutBlock("_snap/");

    publishEmptyPart(store, ns, "a");
    publishEmptyPart(store, ns, "b");   /// tail reaches 4 (> 3) -> dispatches a background publish

    /// the dispatched attempt is now stuck mid-PUT on the snapshot key
    ASSERT_TRUE(backend->awaitBlockEntered()) << "no create-shaped write reached the armed block within 20s";

    /// An unrelated mutation on the SAME table must complete without waiting for the stuck publish.
    EXPECT_NO_THROW(store->dropRef(ns, "a"));
    EXPECT_FALSE(store->resolveRef(ns, "a").has_value());

    backend->releaseBlock();
    store->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_TRUE(listGreatestSnapshotIdForTest(*backend, layout, ns).has_value());
}

/// Review caution (T10 review): a dispatched background publish must never outlive the Pool object
/// it operates on -- `maybeScheduleSnapshotPublish` captures `shared_from_this()` BY VALUE into the
/// dispatch lambda specifically to guarantee this (the classic "background thread references a
/// dangling owner" shutdown segfault, avoided here since a shared_ptr copy keeps the object alive for
/// as long as the thread holds it, regardless of what every OTHER holder does). Proves it directly:
/// blocks a dispatched publish mid-PUT, drops the TEST's own (only) Pool handle while still blocked,
/// and confirms via a `weak_ptr` that the Pool demonstrably survives on the blocked thread's own
/// reference alone. Then unblocks it with no live Pool handle anywhere in this test any more -- a
/// dangling-pointer crash here would abort the whole test binary, the strongest possible signal for
/// this specific hazard.
TEST(CASRefWriterSnapshotPublish, PublishThreadOutlivesDroppedPoolHandleWithoutCrashing)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/publish_outlives_store"};
    PoolConfig config;
    config.snapshot_log_count_threshold = 3;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);

    backend->armPutBlock("_snap/");
    publishEmptyPart(store, ns, "a");
    publishEmptyPart(store, ns, "b");   /// tail reaches 4 (> 3) -> dispatches a background publish
    /// stuck mid-PUT, holding its OWN shared_ptr<Pool> copy
    ASSERT_TRUE(backend->awaitBlockEntered()) << "no create-shaped write reached the armed block within 20s";

    std::weak_ptr<Pool> weak_store = store;
    store.reset();   /// drop the ONLY Pool handle this test holds
    EXPECT_FALSE(weak_store.expired())
        << "the blocked background thread's own shared_ptr copy must keep the Pool alive";

    backend->releaseBlock();
    /// Deterministic, sleep-free: waits for the blocked call to actually RETURN (not merely unblock),
    /// entirely through the backend -- this test holds no Pool handle to wait on any more.
    backend->awaitBlockedCallCompleted();
}

/// Review (T11) — CRITICAL: publishes are NOT serialized, so two overlapping attempts can finish out of
/// order. An OLDER-candidate publish that lands its `_snap` PUT AFTER a newer one already adopted must
/// NOT regress `newest_snapshot_id` back to its older id, and its (monotonically-skipped) adoption must
/// NOT touch the tail counters a newer attempt already reset -- either would drop the txns committed in
/// between, so the NEXT published snapshot would silently omit committed transactions and recovery
/// would lose refs. Deterministic, sleep-free: the fake backend blocks publish #1's PUT (capturing
/// exactly its key) while a higher-id publish #2 runs to completion, then unblocks #1.
TEST(CASRefWriterSnapshotPublish, ConcurrentOutOfOrderPublishDoesNotRegressBaseNorDropCommittedTxns)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/concurrent_publish_monotonic"};
    PoolConfig config;
    /// High thresholds: NO automatic background dispatch -- we drive
    /// `tryPublishSnapshotAndAdvanceCheckpointOnce` directly for full determinism.
    config.snapshot_log_count_threshold = 1ULL << 40;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);

    publishEmptyPart(store, ns, "a");   /// tail: 2 (birth+add, promote)
    publishEmptyPart(store, ns, "b");   /// tail: 4 -- greatest_applied is publish #1's candidate

    /// Block ONLY publish #1's own `_snap` PUT (its exact key is captured on first match); a later,
    /// different `_snap/<id>` key proceeds unblocked.
    backend->armPutBlockFirstMatchOnly("_snap/");

    std::thread publisher1([&] { store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns); });
    /// #1 is parked mid-PUT on `_snap/<older>`, holding no lock
    ASSERT_TRUE(backend->awaitBlockEntered()) << "no create-shaped write reached the armed block within 20s";

    /// While #1 is parked, commit more txns and run publish #2 to COMPLETION: it PUTs a strictly higher
    /// `_snap/<newer>` (unblocked) and adopts it, resetting the tail counters through its own candidate.
    publishEmptyPart(store, ns, "c");
    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    const auto newest_after_2 = store->newestPublishedSnapshotIdForTest(ns);
    ASSERT_TRUE(newest_after_2.has_value());
    ASSERT_EQ(store->tailSinceSnapshotCountForTest(ns), 0u) << "publish #2 covers everything committed so far";

    /// Release #1: on the BUGGY code it now adopts its OLDER candidate, regressing newest below #2
    /// and/or double-subtracting from the counters #2 already reset. The monotonic guard must skip
    /// that adoption entirely -- both the `newest_snapshot_id` write and the counter subtraction.
    backend->releaseBlock();
    publisher1.join();

    const auto newest_after_1 = store->newestPublishedSnapshotIdForTest(ns);
    ASSERT_TRUE(newest_after_1.has_value());
    EXPECT_FALSE(*newest_after_1 < *newest_after_2)
        << "a late-finishing OLDER publish must not regress newest_snapshot_id below the adopted newer one";
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), 0u)
        << "publish #1's skipped (monotonically-superseded) adoption must not subtract from counters "
           "publish #2 already reset -- an unguarded subtraction here would corrupt or underflow them";

    /// Independent proof no committed txn was lost: the NEXT publish's bytes must equal a full log replay.
    /// A regressed base would omit the txns committed while publish #1 was parked.
    publishEmptyPart(store, ns, "d");
    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    const auto snap_id = listGreatestSnapshotIdForTest(*backend, layout, ns);
    ASSERT_TRUE(snap_id.has_value());
    const auto got = readOf(backend, layout.refSnapshotKey(DB::Cas::tests::fixture::fixtureLife(ns), *snap_id));
    ASSERT_TRUE(got.has_value());
    const RefTableState oracle = independentFullReplayForTest(*backend, layout, ns, snap_id);
    EXPECT_EQ(openObject(FormatId::RefSnapshot, got->bytes), encodeRefTableSnapshot(snapshotOf(oracle, ns.string())))
        << "published snapshot bytes must equal replay(all logs through X) -- a regressed base drops txns";
}

/// (I1, review of commit 9093482176a) `clampedCounterSub`'s actual clamp-to-zero branch -- the exact
/// hazard it exists for -- was previously unpinned: `AdoptionSubtractsCapturedCountersUnderConcurrentAppends`
/// subtracts from a counter that never goes below the captured amount (no clamp needed), and in
/// `ConcurrentOutOfOrderPublish...` above the SMALLER candidate is the one parked, so its adoption is
/// skipped entirely by the T11 monotonic guard BEFORE it would ever reach the subtraction -- the clamp
/// is never exercised either way. This test forces the one ordering the guard does NOT catch: the
/// SMALLER candidate adopts (and subtracts) FIRST, then a LARGER candidate -- captured earlier, while
/// the counter still held the region the smaller one just subtracted -- adopts second. Its captured
/// count therefore double-counts that already-subtracted region, and `clampedCounterSub` must clamp
/// to zero rather than wrap a `uint64_t` to ~`UINT64_MAX` (which would permanently re-latch the C4
/// storm trigger in a release build -- no `chassert` to catch it). Deterministic, sleep-free: two
/// `_snap` PUTs are parked independently (both past their own capture, neither yet adopted) via
/// `armPutBlockIndependently`, then released in the specific order that reproduces the hazard.
TEST(CASRefWriterSnapshotPublish, ClampedCounterSubClampsInsteadOfUnderflowingOnOutOfOrderAdoption)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/clamp_out_of_order"};
    PoolConfig config;
    /// High thresholds: NO automatic background dispatch -- we drive
    /// `tryPublishSnapshotAndAdvanceCheckpointOnce` directly for full determinism.
    config.snapshot_log_count_threshold = 1ULL << 40;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);

    publishEmptyPart(store, ns, "a");   /// tail: 2 -- publisher A's (smaller) candidate

    backend->armPutBlockIndependently("_snap/");

    std::thread publisher_a([&] { store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns); });
    backend->awaitAtLeastNKeysBlocked(1);   /// A has captured (candidate=2 txns, count=2) and parked mid-PUT
    const String key_a = *backend->blockedKeysSnapshot().begin();

    publishEmptyPart(store, ns, "b");   /// tail: 4 -- publisher B's (larger) candidate, captured BELOW

    std::thread publisher_b([&] { store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns); });
    backend->awaitAtLeastNKeysBlocked(2);   /// B has ALSO captured (candidate=4 txns, count=4) and parked
    const auto blocked = backend->blockedKeysSnapshot();
    ASSERT_EQ(blocked.size(), 2u) << "both publishers must be parked past their own capture before either adopts";
    String key_b;
    for (const auto & k : blocked)
        if (k != key_a)
            key_b = k;
    ASSERT_FALSE(key_b.empty());

    /// Release the SMALLER candidate first: its monotonic guard passes (newest is still unset), so it
    /// adopts -- newest becomes A's candidate, and the count drops from the live 4 to 2 (4 - captured_A=2).
    backend->releaseKey(key_a);
    publisher_a.join();
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), 2u)
        << "publisher A (smaller candidate) adopts first and subtracts its own captured count safely";

    /// Release the LARGER candidate: its monotonic guard ALSO passes (newest=A's candidate < B's
    /// candidate), so it reaches the subtraction with `captured_count_B == 4` -- but the live counter
    /// is now only 2 (A's adoption already removed the overlapping region). A plain `fetch_sub` here
    /// would wrap to ~UINT64_MAX; `clampedCounterSub` must clamp to 0 instead.
    backend->releaseKey(key_b);
    publisher_b.join();
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), 0u)
        << "clampedCounterSub must clamp to 0, not underflow/wrap, when B's captured count (4) already "
           "includes the region A's earlier adoption already subtracted";

    /// A wrapped counter would read as ~UINT64_MAX, permanently latching `over_threshold` (the C4
    /// storm regression). With the huge threshold configured above, a dispatch firing here can ONLY
    /// mean the counter is corrupted -- a clamped counter of 0 never crosses it.
    const auto dispatched_before = global_counters[ProfileEvents::CASRefSnapshotPublishDispatched];
    for (int i = 0; i < 5; ++i)
        store->resolveRef(ns, "a");
    store->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], dispatched_before)
        << "a correctly-clamped counter must never latch the threshold trigger";
}

/// ===================================================================================
/// C4: bound the read-triggered snapshot-publish dispatch (spec §writer-snapshot-publication). A
/// fold-heavy reader must not turn every ref read into a re-dispatched full-snapshot encode+PUT: an
/// in-flight gate admits at most one publish per table, and a non-Committed outcome arms a bounded
/// per-table backoff instead of re-triggering on the next read. The unfixed code dispatched a new
/// publish on every trigger and never backed off, producing the soak's 46 GB/hr `_snap` PUT storm.
/// ===================================================================================

/// Under a saturated backend (every `_snap` PUT is Unresolved), the read path must NOT re-dispatch a
/// publish on each read: the failure arms the backoff, and while it holds no read re-dispatches.
TEST(CASRefWriterSnapshotPublish, C4LatchBoundedUnderSustainedNonCommittedPublish)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/c4_latch"};

    const CasRequestBudget budget = wedgeTestBudget();

    uint64_t fake_now = 1'000'000;
    PoolConfig config;
    config.snapshot_log_count_threshold = 1;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    config.snapshot_publish_backoff_initial_ms = 5000;   /// the frozen clock keeps the backoff armed
    config.mount_lease_ttl_ms = std::chrono::milliseconds(10'000'000);
    /// Captured by value: `fake_now` never changes and the Pool can outlive this stack frame (a
    /// background publish holds `shared_from_this()`), so a by-reference capture would dangle.
    config.boot_ms_fn = [fake_now] { return fake_now; };
    config.cas_request_budget = budget;
    auto store = openPoolWithConfig(backend, config);
    /// The boot clock above is frozen (it is what keeps the publish backoff armed), so the REQUEST
    /// engine needs its own advancing clock or a saturated publish never reaches its retry window and
    /// reissues for ever. Retained (not discarded) so the assertion below can tell that retry window
    /// from a `once` policy that would give up on the very first attempt.
    auto clock = VirtualRetryClock::installOn(store);

    /// Every `_snap` create is unresolved (backend saturated) and stays that way for the whole call, so
    /// the publish gives up at its own window -- which is one dispatch, which is what this test counts.
    backend->fault_key_substr = "_snap/";
    backend->fault_latched = true;

    publishEmptyPart(store, ns, "a");   /// crosses the threshold -> one dispatch -> fails -> backoff armed
    store->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_GT(clock->pauseCount(), 1u)
        << "the one dispatch above must itself have reissued more than once against the saturated "
           "backend before giving up at its retry window -- a single attempt would not distinguish "
           "this from a non-retrying policy";

    const auto dispatched_before = global_counters[ProfileEvents::CASRefSnapshotPublishDispatched];
    for (int i = 0; i < 30; ++i)
    {
        store->resolveRef(ns, "a");
        store->waitForSnapshotPublishSettleForTest(ns);
    }
    EXPECT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], dispatched_before)
        << "reads within the backoff window must not re-dispatch a publish (the storm latch is broken)";
}

/// Recovery can leave the runtime at a tombstone with a tail already above the threshold. The tombstone
/// is not snapshot-serializable, so admission itself must reject it: letting execution reject it would
/// make settlement immediately dispatch another identical background attempt. A later ordinary record
/// must re-enable the same scheduler.
TEST(CASRefWriterSnapshotPublish, RecoveredSealAboveThresholdDoesNotRedispatchUntilOrdinarySuccessor)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/recovered_seal_no_storm"};

    {
        PoolConfig predecessor_config;
        predecessor_config.snapshot_log_count_threshold = 1ULL << 40;
        predecessor_config.snapshot_log_bytes_threshold = 1ULL << 40;
        auto predecessor = openPoolWithConfig(backend, predecessor_config);
        DB::Cas::tests::fixture::admitLive(*backend, predecessor->layout(), ns);
        const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, predecessor->layout(), ns);
        ASSERT_TRUE(createRaw(backend, predecessor->layout().refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
            .life_epoch = predecessor->liveWriterEpoch(),
            .committed_through = std::nullopt,
            .checkpoint_snapshot_id = std::nullopt,
            .last_epoch_seal = std::nullopt}, 1)));
        publishEmptyPart(predecessor, ns, "before_seal");
    }
    /// The successor mounts a later epoch, so its recovery ends the chain with a tombstone.

    PoolConfig successor_config;
    successor_config.snapshot_log_count_threshold = 0;
    successor_config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto successor = openPoolWithConfig(backend, successor_config);

    EXPECT_TRUE(successor->resolveRef(ns, "before_seal").has_value());
    successor->waitForSnapshotPublishSettleForTest(ns);
    const auto dispatched_at_seal = global_counters[ProfileEvents::CASRefSnapshotPublishDispatched];
    for (int i = 0; i < 5; ++i)
        EXPECT_TRUE(successor->resolveRef(ns, "before_seal").has_value());
    successor->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], dispatched_at_seal)
        << "a recovered seal must not dispatch or re-dispatch an unpublishable snapshot candidate";

    /// One ordinary append transaction above the recovered seal must reopen the scheduler. `dropRef`
    /// is exactly one ordinary ref-log append, unlike `publishEmptyPart`'s two-phase part publication.
    successor->dropRef(ns, "before_seal");
    successor->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], dispatched_at_seal + 1)
        << "an ordinary successor above the seal must make the threshold candidate publishable again";
}

/// While one background publish is in flight (blocked mid-PUT), further reads must NOT dispatch a
/// second: the single-in-flight gate holds `pending_snapshot_publishes` at one per table.
TEST(CASRefWriterSnapshotPublish, C4InFlightGateAdmitsAtMostOne)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/c4_gate"};
    PoolConfig config;
    config.snapshot_log_count_threshold = 0;   /// any nonempty tail triggers
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    /// A setup publisher that meets the second commit's `Writing` lane gives up; without a backoff the
    /// settle re-dispatch retries at once, so the setup always ends compacted.
    config.snapshot_publish_backoff_initial_ms = 0;
    auto store = openPoolWithConfig(backend, config);

    publishEmptyPart(store, ns, "a");
    store->waitForSnapshotPublishSettleForTest(ns);
    ASSERT_TRUE(store->newestPublishedSnapshotIdForTest(ns).has_value());
    ASSERT_EQ(store->tailSinceSnapshotCountForTest(ns), 0u) << "the setup must end with a compacted tail";

    /// Block the first `_snap` PUT so one publisher parks in flight.
    backend->armPutBlockFirstMatchOnly("_snap/");
    std::thread mutator([&] { store->dropRef(ns, "a"); });   /// its detached publisher blocks mid-PUT
    ASSERT_TRUE(backend->awaitBlockEntered()) << "no create-shaped write reached the armed block within 20s";

    /// Many more reads while it is blocked must not admit a second publisher.
    for (int i = 0; i < 20; ++i)
        store->resolveRef(ns, "a");
    EXPECT_EQ(store->pendingSnapshotPublishesForTest(ns), 1)
        << "the in-flight gate must hold background publishes to at most one per table";

    backend->releaseBlock();
    mutator.join();
    store->waitForSnapshotPublishSettleForTest(ns);
}

/// A non-Committed publish defers the next dispatch by the backoff, then a read past the backoff
/// deadline dispatches exactly one retry that publishes a durable snapshot (freshness preserved).
TEST(CASRefWriterSnapshotPublish, C4BackoffDefersThenRetriesAndPublishes)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/c4_backoff"};

    const CasRequestBudget budget = wedgeTestBudget();

    /// Held in a shared atomic, not a plain local: this test mutates the clock after the Pool exists
    /// (below), and the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto fake_now = std::make_shared<std::atomic<uint64_t>>(1'000'000);
    PoolConfig config;
    config.snapshot_log_count_threshold = 1;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    config.snapshot_publish_backoff_initial_ms = 1000;
    config.mount_lease_ttl_ms = std::chrono::milliseconds(10'000'000);
    config.boot_ms_fn = [fake_now] { return fake_now->load(); };
    config.cas_request_budget = budget;
    auto store = openPoolWithConfig(backend, config);
    /// As above: the frozen boot clock drives the backoff decisions, so the request engine gets its
    /// own. Retained (not discarded) so the assertion below can tell the retry window that arms the
    /// backoff from a `once` policy that would give up on the very first attempt.
    auto clock = VirtualRetryClock::installOn(store);

    /// Fail the FIRST dispatch's `_snap` create for the whole call, so it gives up at its own retry
    /// window and arms the backoff; the fault is cleared before the retry below.
    backend->fault_key_substr = "_snap/";
    backend->fault_latched = true;

    publishEmptyPart(store, ns, "a");   /// dispatch -> publish fails -> backoff armed
    store->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_FALSE(listGreatestSnapshotIdForTest(*backend, layout, ns).has_value());
    EXPECT_GT(clock->pauseCount(), 1u)
        << "the failing dispatch above must itself have reissued more than once before giving up and "
           "arming the backoff -- a single attempt would not distinguish this from a non-retrying policy";

    /// A read within the backoff window (frozen clock) must not re-dispatch.
    const auto d1 = global_counters[ProfileEvents::CASRefSnapshotPublishDispatched];
    store->resolveRef(ns, "a");
    store->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], d1)
        << "a read within the backoff window must not re-dispatch";
    EXPECT_FALSE(listGreatestSnapshotIdForTest(*backend, layout, ns).has_value());

    /// Advance past the backoff, with the fault cleared: exactly one retry is dispatched and it publishes.
    backend->disarmFaults();
    *fake_now += 2000;
    store->resolveRef(ns, "a");
    store->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], d1 + 1)
        << "after the backoff elapses exactly one retry is dispatched";
    EXPECT_TRUE(listGreatestSnapshotIdForTest(*backend, layout, ns).has_value())
        << "the retry publishes a durable snapshot (freshness preserved)";
}

/// ===================================================================================
/// rev.6 Task 10 (spec §publish-from-live): the tail counters count ONLY applied txns strictly above
/// `newest_snapshot_id` -- incremented per commit, subtracted (clamped) exactly by adoption. This
/// pins that a successful publish's adoption RESETS the counters rather than merely reducing them: a
/// buggy "subtract a fixed prune count" scheme could let the table's already-covered history keep
/// contributing to the trigger forever.
/// ===================================================================================

/// After a successful publish adopts `newest_snapshot_id`, the trigger arithmetic must restart from
/// zero above it, not keep counting the table's already-covered history: 4 covered + 2 fresh entries
/// must read as 2 (below a 3 threshold), never as 6.
TEST(CASRefWriterSnapshotPublish, TriggerIgnoresEntriesCoveredByNewestSnapshot)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/trigger_covered"};
    PoolConfig config;
    config.snapshot_log_count_threshold = 3;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto store = openPoolWithConfig(backend, config);

    const auto d0 = global_counters[ProfileEvents::CASRefSnapshotPublishDispatched];

    /// Drive ONE successful publish: 4 entries (4 > 3).
    publishEmptyPart(store, ns, "a");
    publishEmptyPart(store, ns, "b");
    store->waitForSnapshotPublishSettleForTest(ns);
    ASSERT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], d0 + 1);
    const auto first_snap = listGreatestSnapshotIdForTest(*backend, layout, ns);
    ASSERT_TRUE(first_snap.has_value());
    EXPECT_TRUE(store->newestPublishedSnapshotIdForTest(ns) == first_snap);
    ASSERT_EQ(store->tailSinceSnapshotCountForTest(ns), 0u);

    /// 2 fresh entries: 2 <= 3, while the covered history (4 entries at/below the snapshot) would push
    /// a covered-counting trigger to 6 > 3. Must not dispatch.
    publishEmptyPart(store, ns, "c");
    store->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], d0 + 1)
        << "entries covered by the newest snapshot must not count toward the trigger";
    EXPECT_TRUE(listGreatestSnapshotIdForTest(*backend, layout, ns) == first_snap);
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), 2u);

    /// Crossing the threshold with the fresh tail alone (4 > 3) dispatches exactly one more publish,
    /// and it covers the whole uncovered tail.
    publishEmptyPart(store, ns, "d");
    store->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefSnapshotPublishDispatched], d0 + 2);
    const auto second_snap = listGreatestSnapshotIdForTest(*backend, layout, ns);
    ASSERT_TRUE(second_snap.has_value());
    EXPECT_TRUE(*first_snap < *second_snap);
    EXPECT_EQ(store->tailSinceSnapshotCountForTest(ns), 0u);
}

/// ===================================================================================
/// Task 11: successor stale-precommit cleanup (spec §Clean Up Old Precommits)
/// ===================================================================================

/// A predecessor's dangling (never-promoted) precommits are swept by the successor mount's first touch
/// of the table; a precommit the SUCCESSOR itself adds under its OWN (current) epoch must survive.
TEST(CASRefWriterStalePrecommitSweep, SweepsOnlyStaleEpochPrecommitsKeepsCurrentEpoch)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/precommit_sweep_basic"};

    {
        /// A predecessor writer leaves THREE precommits dangling (a crash before promote).
        auto predecessor = openPool(backend);
        for (const String & name : {"stale_a", "stale_b", "stale_c"})
        {
            auto build = startBuildFor(predecessor, ns, name);
            const ManifestId id = build->stageManifest({});
            build->precommitAdd(ns, name, id);
            /// no promote -- left dangling, as a crashed build would leave it
        }
    }   /// predecessor destroyed: its mount lease is released

    /// The successor allocates a strictly higher durable writer_epoch; its own FRESH precommit must
    /// survive the sweep its very first touch of the table triggers. The predecessor left its
    /// precommits dangling, so the open pays the unclean-mount observation: fake the clock.
    auto fake_boot = std::make_shared<std::atomic<uint64_t>>(0);
    PoolConfig successor_config;
    successor_config.boot_ms_fn = [fake_boot] { return fake_boot->load(); };
    successor_config.wait_sleep_fn = [fake_boot](uint64_t ms) { *fake_boot += ms; };
    auto successor = openPoolWithConfig(backend, successor_config);
    auto build = startBuildFor(successor, ns, "fresh_x");
    const ManifestId fresh_id = build->stageManifest({});
    build->precommitAdd(ns, "fresh_x", fresh_id);   /// this call's own appendRefOps hoists the sweep first

    const RefTableState replayed = independentFullReplayForTest(*backend, successor->layout(), ns);
    EXPECT_EQ(replayed.getLifecycle(), RefLifecycle::Live);
    EXPECT_TRUE(replayed.getCommitted().empty());
    ASSERT_EQ(replayed.getPrecommits().size(), 1u);
    EXPECT_EQ(replayed.getPrecommits().begin()->first, "fresh_x");
    EXPECT_EQ(replayed.getPrecommits().begin()->second, fresh_id.ref);
}

/// The sweep chunks its removal to `ref_txn_max_ops` stale precommits per transaction (spec
/// §Clean Up Old Precommits), and an interruption (an uncertain PUT, wedging the lane) leaves the
/// remainder harmlessly for a LATER mount's own fresh recovery to finish -- "each chunk re-reads the
/// LIVE state, so a partial sweep just leaves fewer stale bindings for the next chunk (a later retry
/// on this mount, or the next mount's recovery) to find." (Same-mount retry is pinned separately by
/// `FailedSweepRearmsAndRetriesUntilClean`.)
TEST(CASRefWriterStalePrecommitSweep, BoundedBatchesAndInterruptionResumeAcrossMounts)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/precommit_sweep_bounded"};
    /// Derived from `ref_txn_max_ops` (not a literal) so a future cap change cannot silently drop this
    /// back to a single removal chunk: still > the cap, forcing at least two removal chunks.
    constexpr int kTotalStale = static_cast<int>(ref_txn_max_ops) + 200;

    uint64_t e1 = 0;
    {
        auto predecessor = openPool(backend);
        e1 = predecessor->writerEpoch();
    }   /// predecessor released; only its epoch is needed -- the stale precommits are seeded raw below

    /// Seed kTotalStale precommits directly (bypassing any Pool) under the predecessor's epoch,
    /// spread over two raw log objects (each within the per-transaction op ENCODE cap) so recovery
    /// costs only two GETs, not kTotalStale of them.
    {
        std::vector<RefOp> ops1;
        ops1.push_back(namespaceBirthOp());
        for (int i = 0; i < 700; ++i)
        {
            RefOp op;
            op.kind = RefOpKind::OwnerTransition;
            op.new_binding = RefOwnerBinding{RefOwnerKind::Precommit, "stale_" + std::to_string(i), manifestRef(e1, static_cast<uint64_t>(i) + 1, 1)};
            ops1.push_back(op);
        }
        DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{e1, 1}, ops1, std::nullopt});

        std::vector<RefOp> ops2;
        for (int i = 700; i < kTotalStale; ++i)
        {
            RefOp op;
            op.kind = RefOpKind::OwnerTransition;
            op.new_binding = RefOwnerBinding{RefOwnerKind::Precommit, "stale_" + std::to_string(i), manifestRef(e1, static_cast<uint64_t>(i) + 1, 1)};
            ops2.push_back(op);
        }
        DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{e1, 2}, ops2, std::nullopt});
    }
    writeRecoverableCkptForRawFixture(*backend, layout, ns, RefCkpt{
        .life_epoch = e1,
        .committed_through = RefTxnId{e1, 2},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt,
    });

    /// The successor: `fault_latched` below makes ONE simulated ambiguous response wedge the lane
    /// rather than being resolved by the engine's own reissue. `boot_ms_fn` seeds every plane's own
    /// clock at construction and drives the mount lease's deadline math, so freezing it here keeps the
    /// fence alive across the whole retry window; the request engine gets its own separately advancing
    /// clock below, so its reissues still pace forward.
    const CasRequestBudget budget = wedgeTestBudget();
    PoolConfig config;
    config.cas_request_budget = budget;
    config.boot_ms_fn = [] { return uint64_t{0}; };
    auto successor = openPoolWithConfig(backend, config);
    /// The boot clock above is frozen, so the request engine needs its own advancing one: an armed
    /// fault otherwise reissues for ever instead of ending the call at its retry window.
    auto clock = VirtualRetryClock::installOn(successor);

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    /// The successor's own recovery runs first and mints one in-band seal for the dead predecessor
    /// epoch `e1` (its durable ids are `{e1,1}` and `{e1,2}`, so the seal lands at `{e1,3}`) -- that PUT
    /// shares this same `_log/` prefix, so it would eat the fault before the sweep ever gets a chance.
    /// Skip it and land the fault on the sweep's FIRST removal chunk's PUT, as intended. Latched past
    /// the skip, because the write engine reissues within a call: a single-shot fault would be answered
    /// by the next attempt and the chunk would commit.
    backend->fault_skip = 1;
    backend->fault_latched = true;

    /// The sweep is piggybacked on this mount's very first touch; its (uncertain) failure is INSULATED
    /// from the read (resolveRef/listRefs call `sweepStalePrecommitsForRead`, not
    /// `maybeSweepStalePrecommits` directly): the read itself still succeeds.
    EXPECT_NO_THROW(successor->listRefs(ns))
        << "the read-only caller must observe the deferred sweep failure, not throw";
    EXPECT_TRUE(successor->refLaneWedgedForTest(ns));
    backend->disarmFaults();
    EXPECT_GT(clock->pauseCount(), 1u)
        << "the reissues must pace through the injected sleep, never a real one";

    /// The first chunk's request actually landed server-side; the caller just never saw the ack.
    backend->materializePendingDelayedWrite();
    successor.reset();   /// abandoned mid-sweep WITHOUT ever resolving its own wedge in-memory

    /// A THIRD mount (successor-of-the-successor): fresh recovery replays the two raw seed logs PLUS the
    /// first chunk's now-durable removal, sees `needs_stale_precommit_sweep` armed again, and finishes
    /// the remaining stale precommits in exactly one further chunk (<= 1000 remain). `successor` was
    /// abandoned mid-wedge above -- Task 5's drain fails closed on an unresolved PUT, so no clean
    /// farewell was written -> this reclaim is `MountPriorState::UncleanObserved` (rev.6 Task 4), which
    /// pays a real ~36.5s token-stability observation wait here. Inject a fake `boot_ms_fn` +
    /// `wait_sleep_fn` (mirroring `CASMountOpenWaits.UncleanOpenPaysOnlyTheObservationWindow`) so it
    /// resolves instantly.
    /// Held in a shared atomic, not a plain local: the Pool can outlive this stack frame (a background
    /// publish holds `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto resumer_fake_boot = std::make_shared<std::atomic<uint64_t>>(0);
    PoolConfig resumer_config;
    resumer_config.boot_ms_fn = [resumer_fake_boot] { return resumer_fake_boot->load(); };
    resumer_config.wait_sleep_fn = [resumer_fake_boot](uint64_t ms) { *resumer_fake_boot += ms; };
    auto resumer = openPoolWithConfig(backend, resumer_config);
    EXPECT_NO_THROW(resumer->listRefs(ns));

    const RefTableState final_state = independentFullReplayForTest(*backend, layout, ns);
    EXPECT_EQ(final_state.getLifecycle(), RefLifecycle::Live);
    EXPECT_TRUE(final_state.getPrecommits().empty()) << "every stale precommit must eventually be swept";

    /// Bounded batches: exactly THREE NEW `_log/` objects (epoch > e1) were needed -- never kTotalStale
    /// individual removals, and one more than before INV-2 went in-band. In order: `{e1+1,1}` the
    /// successor's own (delayed-delivered) FIRST removal chunk; `{e1+1,2}` the epoch seal that closes
    /// the successor's own epoch once IT becomes dead in turn -- minted by `resumer`'s recovery, since
    /// `successor` was abandoned mid-sweep without a clean farewell and never sealed itself; and
    /// `{e1+2,1}` the resumer's own SECOND removal chunk, finishing the remaining stale precommits.
    size_t new_log_objects = 0;
    {
        String cursor;
        for (;;)
        {
            const ListPage page = listForTest(backend, layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)), cursor, 1000);
            for (const ListedKey & lk : page.keys)
            {
                const auto parsed = layout.parseRefObjectKey(lk.key);
                if (parsed && parsed->life_id == DB::Cas::tests::fixture::fixtureLife(ns).incarnation
                    && parsed->kind == RefObjectKind::Log && parsed->txn_id.writer_epoch != e1)
                    ++new_log_objects;
            }
            if (page.next_cursor.empty())
                break;
            cursor = page.next_cursor;
        }
    }
    EXPECT_EQ(new_log_objects, 3u);
}

/// S13 regression fix (triage `.superpowers/sdd/s13-triage-report.md`, run 20260713T172032_S13_seed42):
/// a FAILED sweep attempt must NOT consume the once-per-mount shot. The failure re-arms
/// `needs_stale_precommit_sweep` (with a bounded backoff, so a saturated backend is not stormed), the
/// read that piggybacked the sweep still succeeds, and a later trigger -- here a mutation -- retries until
/// a pass completes verified clean, clearing the flag permanently. Each reclaimed binding is audited by
/// exactly one `precommit_reclaim` CA-log event.
TEST(CASRefWriterStalePrecommitSweep, FailedSweepRearmsAndRetriesUntilClean)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/precommit_sweep_retry"};

    /// One shared injected clock for both incarnations, held in a shared atomic rather than a plain
    /// local: the successor Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle. The successor's wait
    /// hook below advances this same clock, so both mount observation and the later sweep-backoff
    /// deadline are deterministic.
    auto fake_now = std::make_shared<std::atomic<uint64_t>>(1'000'000);
    auto mount_wait_calls = std::make_shared<std::atomic<size_t>>(0);
    const auto fake_clock = [fake_now] { return fake_now->load(); };

    {
        /// A predecessor writer leaves THREE precommits dangling (a crash before promote).
        PoolConfig pred_config;
        pred_config.mount_lease_ttl_ms = std::chrono::milliseconds(10'000'000);
        pred_config.boot_ms_fn = fake_clock;
        auto predecessor = openPoolWithConfig(backend, pred_config);
        std::vector<PartWriteTxnPtr> predecessor_builds;
        for (const String & name : {"stale_a", "stale_b", "stale_c"})
        {
            auto build = startBuildFor(predecessor, ns, name);
            const ManifestId id = build->stageManifest({});
            build->precommitAdd(ns, name, id);
            /// no promote -- left dangling, as a crashed build would leave it
            predecessor_builds.push_back(std::move(build));
        }
    }   /// all three cleanup duties remain pending; predecessor publishes no clean farewell

    /// The successor: a tight retry budget so ONE simulated ambiguous response wedges rather than
    /// transparently retries away (mirrors the wedge-semantics tests in this file exactly).
    const CasRequestBudget budget = wedgeTestBudget();
    PoolConfig config;
    config.cas_request_budget = budget;
    config.mount_lease_ttl_ms = std::chrono::milliseconds(10'000'000);
    config.boot_ms_fn = fake_clock;
    config.wait_sleep_fn = [fake_now, mount_wait_calls](uint64_t ms)
    {
        ++(*mount_wait_calls);
        *fake_now += ms;
    };
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<SharedEventLog>();
    auto successor = openPoolWithConfig(backend, config);
    EXPECT_GT(mount_wait_calls->load(), 0u)
        << "the unclean predecessor must exercise the injected mount-observation wait";

    successor->setEventSink([seen](const CasEvent & e)
    {
        seen->push(e);
    });
    /// The boot clock this test drives the sweep backoff on is its own; the request engine gets a
    /// separate advancing clock, or an armed fault reissues for ever instead of ending its call.
    auto clock = VirtualRetryClock::installOn(successor);

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    /// The successor's own recovery runs first and mints one in-band seal for the predecessor's now-dead
    /// epoch (its three precommits are its only durable ids, so the seal takes the very next slot) --
    /// that PUT shares this same `_log/` prefix, so it would eat the fault before the sweep gets a turn.
    /// Skip it and land the fault on the sweep's FIRST removal chunk's PUT, as intended. Latched past
    /// the skip, because the write engine reissues within a call.
    backend->fault_skip = 1;
    backend->fault_latched = true;

    /// FIRST trigger (read path): the sweep's removal PUT is uncertain -> the lane wedges; the read
    /// itself still succeeds -- but the shot must NOT be consumed: the flag is re-armed for a later trigger.
    EXPECT_NO_THROW(successor->listRefs(ns));
    EXPECT_TRUE(successor->refLaneWedgedForTest(ns));
    EXPECT_TRUE(successor->needsStalePrecommitSweepForTest(ns))
        << "a failed sweep must re-arm needs_stale_precommit_sweep, not consume the once-per-mount shot";
    backend->disarmFaults();
    EXPECT_GT(clock->pauseCount(), 1u)
        << "the reissues must pace through the injected sleep, never a real one";

    /// Within the backoff window (the injected clock has not advanced) a read must NOT re-attempt --
    /// the bounded-backoff storm latch: no request on the ref log, flag still armed.
    const auto log_requests = [&]
    {
        return std::ranges::count_if(backend->requestJournal(), [](const String & request) { return request.contains("_log/"); });
    };
    const auto log_requests_before = log_requests();
    EXPECT_NO_THROW(successor->listRefs(ns));
    EXPECT_EQ(log_requests(), log_requests_before)
        << "within the backoff window the sweep must not re-attempt (PUT-storm latch)";
    EXPECT_TRUE(successor->needsStalePrecommitSweepForTest(ns));

    /// The lost response later lands server-side; past the backoff deadline the NEXT trigger (a
    /// mutation this time) retries: the lane resolves its wedge (the first chunk's removals become
    /// durable and applied), the re-pass verifies clean, and the flag clears permanently.
    backend->materializePendingDelayedWrite();
    *fake_now += 60'000;   /// beyond any armed backoff (initial 200 ms, max 30 s)
    EXPECT_NO_THROW(publishEmptyPart(successor, ns, "fresh"));
    EXPECT_FALSE(successor->refLaneWedgedForTest(ns));
    EXPECT_FALSE(successor->needsStalePrecommitSweepForTest(ns))
        << "a verified-clean sweep clears the flag permanently";

    /// Ground truth: every stale binding reclaimed; the successor's own committed work intact.
    const RefTableState final_state = independentFullReplayForTest(*backend, layout, ns);
    EXPECT_EQ(final_state.getLifecycle(), RefLifecycle::Live);
    EXPECT_TRUE(final_state.getPrecommits().empty());
    EXPECT_TRUE(final_state.getCommitted().contains("fresh"));

    /// Audit (INTROSPECTION-1): exactly ONE `precommit_reclaim` event per reclaimed stale binding --
    /// this is what makes the S13 card's "abandoned precommits reclaimed" counter falsifiable.
    std::vector<String> reclaimed_refs;
    for (const CasEvent & e : seen->typed(CasLogEventType::PrecommitRemove))
    {
        reclaimed_refs.push_back(e.ref_name);
        EXPECT_EQ(e.status, CasEventStatus::Ok);
        EXPECT_EQ(e.reason, CasReasonCode::WriterSuperseded);
        EXPECT_EQ(e.namespace_, ns.string());
        EXPECT_FALSE(e.manifest_id.empty());
        EXPECT_NE(e.writer_epoch, 0u);
        EXPECT_LT(e.writer_epoch, successor->liveWriterEpoch()) << "the superseded epoch, not the live one";
        EXPECT_TRUE(e.ref_log_id.empty());
    }
    std::sort(reclaimed_refs.begin(), reclaimed_refs.end());
    EXPECT_EQ(reclaimed_refs, (std::vector<String>{"stale_a", "stale_b", "stale_c"}));
}

/// Verified-clean semantics: a sweep that finds NOTHING stale clears the flag on its very first pass
/// and emits no reclaim event (so "no abandons" and "reclaim broken" stay distinguishable in the
/// audit log).
TEST(CASRefWriterStalePrecommitSweep, VerifiedCleanSweepClearsFlagWithoutEvents)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/precommit_sweep_clean"};

    {
        auto predecessor = openPool(backend);
        publishEmptyPart(predecessor, ns, "committed_x");   /// committed work only; nothing dangles
    }

    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<SharedEventLog>();
    auto successor = openPool(backend);
    successor->setEventSink([seen](const CasEvent & e)
    {
        seen->push(e);
    });

    EXPECT_NO_THROW(successor->listRefs(ns));
    EXPECT_FALSE(successor->needsStalePrecommitSweepForTest(ns))
        << "a clean first pass IS the verified-clean sweep: the flag clears without any removal";
    const std::vector<CasEvent> observed = seen->snapshot();
    EXPECT_EQ(std::count_if(observed.begin(), observed.end(), [](const CasEvent & e)
        {
            return e.event_type == CasLogEventType::PrecommitRemove;
        }), 0);
}

namespace
{

/// Every log id of `ns`'s fixture life, in id order.
std::vector<RefTxnId> listLogIdsForTest(Backend & backend, const Layout & layout, const RootNamespace & ns)
{
    const NamespaceLifeId life = DB::Cas::tests::fixture::fixtureLife(ns);
    DB::Cas::tests::OperationForTest op(backend);
    std::vector<RefTxnId> ids;
    String cursor;
    do
    {
        const ListPage page = (*op).list(layout.namespaceStreamPrefix(life), cursor, 1000, Retry::standard());
        for (const ListedKey & listed : page.keys)
        {
            const auto parsed = layout.parseRefObjectKey(listed.key);
            if (parsed && parsed->life_id == life.incarnation && parsed->kind == RefObjectKind::Log)
                ids.push_back(parsed->txn_id);
        }
        cursor = page.next_cursor;
    } while (!cursor.empty());
    std::sort(ids.begin(), ids.end());
    return ids;
}

}

TEST(CASRefWriterStalePrecommitSweep, ReadingEpochWithStalePrecommitsWritesATombstoneAndOneRemoval)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/reading_epoch_stale_precommit"};
    const NamespaceLifeId life = DB::Cas::tests::fixture::fixtureLife(ns);

    {
        auto predecessor = openPool(backend);
        ASSERT_EQ(predecessor->liveWriterEpoch(), 1u);
        auto build = startBuildFor(predecessor, ns, "stale");
        build->precommitAdd(ns, "stale", build->stageManifest({}));
    }
    /// The abandoned build leaves a cleanup duty, so the shutdown skips its farewell. The slot is rewritten as
    /// the clean farewell this case needs: epoch 1 had no ref-log request in flight.
    {
        DB::Cas::tests::OperationForTest op(*backend);
        const String mount_key = Layout("p").mountKey("test");
        const auto got = (*op).read(mount_key, Retry::once());
        ASSERT_TRUE(got.has_value());
        MountLease farewell = decodeMountLease(got->bytes);
        ASSERT_EQ(farewell.writer_epoch, 1u);
        farewell.min_active_build_sequence = std::numeric_limits<uint64_t>::max();
        farewell.last_unclean_epoch = 0;
        farewell.seq += 1;
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(mount_key, encodeMountLease(farewell), got->etag, Retry::once())));
    }

    auto reader = openPool(backend);
    ASSERT_EQ(reader->liveEpochPairForTest(), (LiveEpochPair{2, 0})) << "the read epoch's recovery is lazy";
    const Layout & layout = reader->layout();
    const std::vector<RefTxnId> before = listLogIdsForTest(*backend, layout, ns);
    ASSERT_FALSE(before.empty());
    const RefTxnId last = before.back();
    ASSERT_EQ(last.writer_epoch, 1u);
    const RefTxnId tombstone_id{1, last.ref_sequence + 1};
    const uint64_t ckpt_writes = backend->writeCount(layout.refCkptKey(life));

    EXPECT_NO_THROW(reader->listRefs(ns));

    std::vector<RefTxnId> expected = before;
    expected.push_back(tombstone_id);
    expected.push_back(RefTxnId{2, 1});
    EXPECT_EQ(listLogIdsForTest(*backend, layout, ns), expected) << "exactly a tombstone and one removal";
    const auto tombstone = readOf(backend, layout.refLogKey(life, tombstone_id));
    ASSERT_TRUE(tombstone);
    const RefLogTxn tombstone_txn = decodeRefLogTxn(openObject(FormatId::RefLog, tombstone->bytes), ns.string(), tombstone_id);
    EXPECT_TRUE(refLogTxnIsEpochSeal(tombstone_txn));
    EXPECT_EQ(tombstone_txn.next_epoch, std::optional<uint64_t>{2});
    const auto removal = readOf(backend, layout.refLogKey(life, RefTxnId{2, 1}));
    ASSERT_TRUE(removal);
    const RefLogTxn removal_txn = decodeRefLogTxn(openObject(FormatId::RefLog, removal->bytes), ns.string(), RefTxnId{2, 1});
    EXPECT_FALSE(refLogTxnIsEpochSeal(removal_txn));
    EXPECT_EQ(removal_txn.prev_epoch_seal, std::make_optional(tombstone_id));
    EXPECT_FALSE(reader->needsStalePrecommitSweepForTest(ns));
    EXPECT_EQ(backend->writeCount(layout.refCkptKey(life)), ckpt_writes);
}

TEST(CASRefWriterSnapshotPublish, ReadingEpochDoesNotPublish)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/reading_epoch_no_publish"};
    const NamespaceLifeId life = DB::Cas::tests::fixture::fixtureLife(ns);

    {
        auto writer = openPool(backend);
        ASSERT_EQ(writer->liveWriterEpoch(), 1u);
        publishEmptyPart(writer, ns, "a");
        publishEmptyPart(writer, ns, "b");
        publishEmptyPart(writer, ns, "c");
    }   /// a clean farewell; the tail is above the reader's threshold

    PoolConfig config;
    config.snapshot_log_count_threshold = 1;
    config.snapshot_log_bytes_threshold = 1ULL << 40;
    auto reader = openPoolWithConfig(backend, config);
    ASSERT_EQ(reader->liveEpochPairForTest(), (LiveEpochPair{2, 0})) << "the read epoch's recovery is lazy";
    const Layout & layout = reader->layout();
    const uint64_t ckpt_writes = backend->writeCount(layout.refCkptKey(life));

    EXPECT_EQ(reader->listRefs(ns).size(), 3u);
    EXPECT_GT(reader->tailSinceSnapshotCountForTest(ns), config.snapshot_log_count_threshold);
    EXPECT_EQ(reader->pendingSnapshotPublishesForTest(ns), 0);
    reader->waitForSnapshotPublishSettleForTest(ns);
    EXPECT_FALSE(listGreatestSnapshotIdForTest(*backend, layout, ns).has_value());
    EXPECT_EQ(backend->writeCount(layout.refCkptKey(life)), ckpt_writes);
}

/// ===================================================================================
/// C1: self-remount establishes a fresh ref-protocol incarnation (spec §Startup And Recovery /
/// §write-fence). A self-remount bumps the durable writer_epoch, so every ref transaction it stamps
/// afterward sorts strictly above any log a dead-incarnation or same-uuid twin left durable under an
/// older epoch, and it drops its stale in-memory cache so the next touch re-recovers under the new
/// epoch. The unfixed code kept the open-time `process_epoch` and the cached tables across the fence-out.
/// ===================================================================================

namespace
{

/// Fence out the mount lease so `tryRemountOnce` reclaims a fresh incarnation (mirrors
/// gtest_cas_pool.cpp's fenceOutMount, without its ASSERT_ macros so it can run outside a fixture).
void fenceOutRefMount(Backend & backend, const String & mount_key)
{
    DB::Cas::tests::OperationForTest op(backend);
    const auto got = (*op).read(mount_key, Retry::standard());
    MountLease m = decodeMountLease(got->bytes);
    m.gc_fenced = true;
    m.seq += 1;
    (void)(*op).replace(mount_key, encodeMountLease(m), got->etag, Retry::standard());
}

/// The greatest `_log/<id>` transaction id currently present for `ns` (independent of any Pool cache).
std::optional<RefTxnId> listGreatestLogIdForTest(Backend & backend, const Layout & layout, const RootNamespace & ns)
{
    DB::Cas::tests::OperationForTest op(backend);
    std::optional<RefTxnId> greatest;
    String cursor;
    for (;;)
    {
        const ListPage page = (*op).list(layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)), cursor, 1000, Retry::standard());
        for (const ListedKey & lk : page.keys)
        {
            const auto parsed = layout.parseRefObjectKey(lk.key);
            if (parsed && parsed->life_id == DB::Cas::tests::fixture::fixtureLife(ns).incarnation && parsed->kind == RefObjectKind::Log
                && (!greatest || *greatest < parsed->txn_id))
                greatest = parsed->txn_id;
        }
        if (page.next_cursor.empty())
            break;
        cursor = page.next_cursor;
    }
    return greatest;
}

/// Seed a same-uuid TWIN incarnation that bumped the durable writer_epoch and durably DROPPED `ref_name`
/// (its committed binding `old_ref`) at `{twin_epoch, 1}` -- an id that sorts strictly above every log a
/// Pool wrote under its own (lower) open-time epoch. Returns the twin's epoch.
/// The twin first closes the chain with its tombstone in the slot after the previous epoch's greatest
/// id, and its drop names that tombstone: without it the drop is not on the chain.
uint64_t seedTwinDrop(const BackendPtr & backend, const Layout & layout, const RootNamespace & ns,
                      const String & ref_name, const ManifestRef & old_ref)
{
    uint64_t greatest_in_previous_epoch = 0;
    uint64_t previous_epoch = 0;
    for (const ListedKey & lk : listForTest(
             backend, layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)), "", 1000).keys)
    {
        const auto parsed = layout.parseRefObjectKey(lk.key);
        if (!parsed || parsed->kind != RefObjectKind::Log)
            continue;
        if (parsed->txn_id.writer_epoch > previous_epoch
            || (parsed->txn_id.writer_epoch == previous_epoch && parsed->txn_id.ref_sequence > greatest_in_previous_epoch))
        {
            previous_epoch = parsed->txn_id.writer_epoch;
            greatest_in_previous_epoch = parsed->txn_id.ref_sequence;
        }
    }

    const uint64_t twin_epoch = allocateWriterEpochForTest(backend, layout, "test");
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, DB::Cas::tests::tombstoneTxn(
        ns.string(), RefTxnId{previous_epoch, greatest_in_previous_epoch + 1}, twin_epoch));
    RefLogTxn twin;
    twin.ns = ns.string();
    twin.txn_id = RefTxnId{twin_epoch, 1};
    twin.prev_epoch_seal = RefTxnId{previous_epoch, greatest_in_previous_epoch + 1};
    RefOp drop;
    drop.kind = RefOpKind::OwnerTransition;
    drop.old_binding = RefOwnerBinding{RefOwnerKind::Committed, ref_name, old_ref};
    twin.ops = {drop};
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, twin);
    return twin_epoch;
}

}

namespace
{

/// Drops `ref` with the fence generation moved after the log create and before the install: the log is
/// durable, the drop is not acknowledged and the lane needs recovery.
void strandDurableDropAfterLostAdmission(const PoolPtr & store, const BackendPtr & backend,
                                         const RootNamespace & ns, const String & ref)
{
    publishEmptyPart(store, ns, ref);
    ASSERT_TRUE(store->resolveRef(ns, ref).has_value());
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, store->layout(), ns).value();
    const std::optional<RefTxnId> before = listGreatestLogIdForLifeForTest(*backend, store->layout(), life);
    ASSERT_TRUE(before);

    store->setCarveHookForTest([&store](CasRefLedger::CarvePhaseForTest phase)
    {
        if (phase == CasRefLedger::CarvePhaseForTest::PostDurableInstall)
            DB::Cas::tests::rearmMountFenceAfterAnomalyForTest(store);
    });
    DB::Cas::tests::expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR,
        "is durable but was not acknowledged", [&] { store->dropRef(ns, ref); });
    store->setCarveHookForTest(nullptr);

    const RefTxnId dropped{before->writer_epoch, before->ref_sequence + 1};
    EXPECT_TRUE(readOf(backend, store->layout().refLogKey(life, dropped))) << "the drop's log is durable";
    EXPECT_EQ(listGreatestLogIdForLifeForTest(*backend, store->layout(), life), std::make_optional(dropped));
    EXPECT_EQ(store->laneStateForTest(ns), RefLaneState::NeedsRecovery);
}

}

/// A durable but unacknowledged step means different things per step: a promoted part can come back
/// after a restart, a precommitted one is never published. The texts must differ.
TEST(CASRefWriterAppendLane, DurableUnconfirmedTextNamesPrecommitAndPromoteApart)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/durable-unconfirmed-steps"};
    publishEmptyPart(store, ns, "x");

    /// Moves the fence generation after the step's log is durable, then remounts so the next step runs on
    /// a fresh runtime.
    auto messageOf = [&](const std::function<void()> & step)
    {
        store->setCarveHookForTest([&store](CasRefLedger::CarvePhaseForTest phase)
        {
            if (phase == CasRefLedger::CarvePhaseForTest::PostDurableInstall)
                DB::Cas::tests::rearmMountFenceAfterAnomalyForTest(store);
        });
        String message;
        try
        {
            step();
        }
        catch (const DB::Exception & e)
        {
            message = e.message();
        }
        store->setCarveHookForTest(nullptr);
        fenceOutRefMount(*backend, store->layout().mountKey("test"));
        EXPECT_TRUE(store->tryRemountOnce());
        return message;
    };

    auto precommitted = startBuildFor(store, ns, "pre");
    const ManifestId pre_id = precommitted->stageManifest({});
    const String precommit_message = messageOf([&] { precommitted->precommitAdd(ns, "pre", pre_id); });
    precommitted.reset();

    auto promoted = startBuildFor(store, ns, "prom");
    const ManifestId prom_id = promoted->stageManifest({});
    promoted->precommitAdd(ns, "prom", prom_id);
    const String promote_message = messageOf([&] { promoted->promote(ns, "prom", promoted->buildId(), prom_id); });
    promoted.reset();

    /// A kind other than promote must not carry the promote-only note.
    const String drop_message = messageOf([&] { store->dropRef(ns, "x"); });
    EXPECT_NE(drop_message.find("is durable but was not acknowledged"), String::npos) << drop_message;
    EXPECT_EQ(drop_message.find("promoted part returns"), String::npos) << drop_message;

    EXPECT_NE(precommit_message.find("never published"), String::npos) << precommit_message;
    EXPECT_EQ(precommit_message.find("may still take effect"), String::npos) << precommit_message;
    EXPECT_NE(promote_message.find("is durable but was not acknowledged"), String::npos) << promote_message;
    EXPECT_NE(promote_message.find("may still take effect"), String::npos) << promote_message;
    EXPECT_EQ(promote_message.find("restart"), String::npos) << promote_message;
    EXPECT_EQ(promote_message.find("never published"), String::npos) << promote_message;
}

TEST(CASRefWriterAppendLane, LostAdmissionAfterDurablePutNeedsRecoveryAndIsNotAcknowledged)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    strandDurableDropAfterLostAdmission(store, backend, RootNamespace{"srv1/lost_admission"}, "x");
}

TEST(CASRefWriterAppendLane, DurableUnacknowledgedAppendIsReplayedByRecovery)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/lost_admission_replayed"};
    strandDurableDropAfterLostAdmission(store, backend, ns, "x");

    fenceOutRefMount(*backend, store->layout().mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());
    EXPECT_FALSE(store->resolveRef(ns, "x").has_value()) << "a durable log on the chain is history";
}

/// A fence-loss generation is a rejection marker, not a runtime admission token. If remount then loses
/// to a foreign owner, neither a warm name nor a never-seen name may select/materialize a runtime under
/// that intermediate generation; the predecessor remains only as a detached diagnostic object.
TEST(CASRefWriterRemount, FailedRemountPublishesNoRuntimeUnderFenceLossGeneration)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace existing{"srv1/failed-remount-existing"};
    const RootNamespace never_seen{"srv1/failed-remount-never-seen"};

    publishWithProductionBirth(store, existing, "a");
    const uint64_t predecessor_runtime = store->refTableRuntimeIdentityForTest(existing);
    const uint64_t predecessor_generation
        = store->refTableRuntimeAdmittedFenceGenerationForTest(existing);
    const size_t cached_before = store->refTablesCachedCountForTest();
    ASSERT_NE(predecessor_runtime, 0u);
    ASSERT_EQ(predecessor_generation, store->fenceGeneration());

    const String mount_key = layout.mountKey("test");
    const auto got = readOf(backend, mount_key);
    ASSERT_TRUE(got);
    MountLease foreign = decodeMountLease(got->bytes);
    foreign.server_uuid = foreign.server_uuid + UInt128{1};
    foreign.seq += 1;
    {
        CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
        CasOperation op = requests.admit();
        ASSERT_TRUE(std::holds_alternative<Committed>(op.replace(mount_key, encodeMountLease(foreign), got->etag, Retry::standard())));
    }

    store->tripMountLost();
    const uint64_t rejected_generation = store->fenceGeneration();
    ASSERT_NE(rejected_generation, predecessor_generation);
    EXPECT_FALSE(store->tryRemountOnce());
    EXPECT_FALSE(store->mayMutate());

    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->resolveRef(existing, "a"); });
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->resolveRef(never_seen, "a"); });
    EXPECT_EQ(store->refTablesCachedCountForTest(), cached_before);
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(existing), predecessor_runtime);
    EXPECT_EQ(store->refTableRuntimeAdmittedFenceGenerationForTest(existing), predecessor_generation);
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(never_seen), 0u);
    EXPECT_NE(store->refTableRuntimeAdmittedFenceGenerationForTest(existing), rejected_generation);

    /// Make the foreign occupant terminal before teardown; it remains foreign and is never taken over.
    fenceOutRefMount(*backend, mount_key);
}

/// C1/N1 (stale cache): a warm table whose committed ref a twin durably dropped must re-recover to the
/// twin's view after a self-remount. The unfixed code kept the stale cache and still resolved the ref.
TEST(CASRefWriterRemount, ReRecoversStaleCacheToTwinDrop)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/remount_twin_view"};

    const ManifestId a_id = publishEmptyPart(store, ns, "a");
    ASSERT_TRUE(store->resolveRef(ns, "a").has_value());
    const uint64_t e1 = store->liveWriterEpoch();
    const uint64_t predecessor_runtime = store->refTableRuntimeIdentityForTest(ns);
    const NamespaceLifeId predecessor_life = *store->refTableLifeForTest(ns);
    const uint64_t predecessor_generation = store->refTableRuntimeAdmittedFenceGenerationForTest(ns);

    /// A same-uuid twin bumped the durable epoch and durably dropped "a"; this Pool's warm cache never
    /// observed it.
    const uint64_t twin_epoch = seedTwinDrop(backend, layout, ns, "a", a_id.ref);
    ASSERT_GT(twin_epoch, e1);
    ASSERT_TRUE(store->resolveRef(ns, "a").has_value()) << "precondition: the warm cache is stale";

    fenceOutRefMount(*backend, layout.mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());
    EXPECT_GT(store->liveWriterEpoch(), twin_epoch);

    /// The remount dropped the stale runtime: the next read re-recovers from the durable objects and
    /// adopts the twin's drop -- "a" is gone.
    EXPECT_FALSE(store->resolveRef(ns, "a").has_value())
        << "a self-remount must re-recover the table under the new epoch, adopting the twin's drop";
    EXPECT_NE(store->refTableRuntimeIdentityForTest(ns), predecessor_runtime);
    EXPECT_EQ(store->refTableLifeForTest(ns), predecessor_life);
    EXPECT_NE(store->refTableRuntimeAdmittedFenceGenerationForTest(ns), predecessor_generation);
    EXPECT_EQ(store->refTableRuntimeAdmittedFenceGenerationForTest(ns), store->fenceGeneration());
}

/// C1/N2 (epoch routing + ordering): a post-remount append must stamp its log with the fresh
/// incarnation's live epoch, landing strictly above a twin's durable log (the pagination premise
/// "a new log is never inserted at or below an already durable table log id"). The unfixed code stamped
/// the stale open-time epoch, which sorts BELOW a higher-epoch twin log.
TEST(CASRefWriterRemount, PostRemountAppendCarriesLiveEpochSortingAboveTwinLogs)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/remount_epoch_order"};

    const ManifestId a_id = publishEmptyPart(store, ns, "a");
    const uint64_t e1 = store->liveWriterEpoch();
    const uint64_t twin_epoch = seedTwinDrop(backend, layout, ns, "a", a_id.ref);
    ASSERT_GT(twin_epoch, e1);

    fenceOutRefMount(*backend, layout.mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());
    const uint64_t e2 = store->liveWriterEpoch();
    ASSERT_GT(e2, twin_epoch);

    publishEmptyPart(store, ns, "b");
    const auto greatest = listGreatestLogIdForTest(*backend, layout, ns);
    ASSERT_TRUE(greatest.has_value());
    EXPECT_EQ(greatest->writer_epoch, e2)
        << "the newest ref log must carry the fresh incarnation's epoch and be the greatest id";
    EXPECT_GT(*greatest, (RefTxnId{twin_epoch, 1}))
        << "the post-remount append must sort strictly above the twin's log";
}

/// C1 (wedge disposition): a wedged append lane's runtime (and its wedge) is dropped on a self-remount,
/// the next touch re-recovers a clean lane, and appends resume without hanging. The unfixed code kept the
/// wedged runtime cached across the remount. The drop is a plain cache detach and needs to certify
/// nothing: the undecided PUT the wedge describes is settled by the seal the next recovery writes into
/// its slot -- see `quiesceRefTablesForRemount`'s doc comment (`CasPool.h`).
TEST(CASRefWriterRemount, DiscardsWedgeAndLaneRemainsUsable)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    /// The self-remount below blocks on nothing (see
    /// `CASRemountWaits.UnresolvedWedgeRemountPaysNoWaitEither`, `gtest_cas_pool.cpp`); the injected
    /// `boot_ms_fn`/`wait_sleep_fn` keep this test off the real clock anyway. Held in a shared atomic,
    /// not a plain local: the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto fake_boot = std::make_shared<std::atomic<uint64_t>>(0);
    PoolConfig config;
    config.cas_request_budget = budget;
    config.boot_ms_fn = [fake_boot] { return fake_boot->load(); };
    config.wait_sleep_fn = [fake_boot](uint64_t ms) { *fake_boot += ms; };
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/remount_wedge"};
    publishEmptyPart(store, ns, "x");
    publishEmptyPart(store, ns, "y");

    /// Wedge the lane: every attempt of the log create is unresolved and nothing lands server-side.
    auto clock = VirtualRetryClock::installOn(store);
    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropRef(ns, "x"); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));

    fenceOutRefMount(*backend, layout.mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());

    EXPECT_FALSE(store->refLaneWedgedForTest(ns))
        << "a self-remount discards the in-memory wedge with the detached runtime";

    /// The lane is usable, not hung: a fresh append completes and carries the live epoch.
    EXPECT_NO_THROW(store->dropRef(ns, "y"));
    EXPECT_FALSE(store->resolveRef(ns, "y").has_value());
    const auto greatest = listGreatestLogIdForTest(*backend, layout, ns);
    ASSERT_TRUE(greatest.has_value());
    EXPECT_EQ(greatest->writer_epoch, store->liveWriterEpoch());
}

/// C1 residual: a flush leader that passed the top-of-flush gate BEFORE a self-remount and stalled
/// mid-flush (here parked at the pre-carve hook, post-top-gate / pre-allocate) across the whole
/// fence-loss + remount window must NOT, on resume, allocate an id and PUT a transaction validated
/// against its now-stale detached cache. The pre-allocate `superseded_by_remount` re-check fails it
/// closed: the caller gets the failure and no backend `_log` object is created.
TEST(CASRefWriterRemount, SupersededLeaderMidFlushFailsClosedCreatesNoObject)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    /// This test parks a flush leader (`leader_active` stays true) across the ENTIRE `tryRemountOnce`
    /// call below by construction (`release` is only set AFTER `tryRemountOnce` returns). Keep the
    /// request budget at the file's usual tiny-wedge-test values so every bounded wait on that path
    /// stays well under a second.
    CasRequestBudget budget;
    budget.attempt_timeout_ms = 100;
    budget.lease_safety_margin_ms = 100;
    /// Held in a shared atomic, not a plain local: the Pool can outlive this stack frame (a background
    /// publish holds `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto fake_boot = std::make_shared<std::atomic<uint64_t>>(0);
    PoolConfig config;
    config.cas_request_budget = budget;
    config.boot_ms_fn = [fake_boot] { return fake_boot->load(); };
    config.wait_sleep_fn = [fake_boot](uint64_t ms) { *fake_boot += ms; };
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/remount_midflush"};
    publishEmptyPart(store, ns, "x");
    const auto greatest_before = listGreatestLogIdForTest(*backend, layout, ns);
    ASSERT_TRUE(greatest_before.has_value());

    /// Park the next flush leader at the pre-carve hook (post-top-gate, pre-allocate). Fires once.
    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    std::atomic<bool> hook_fired{false};
    store->setRefPreCarveHookForTest([&]
    {
        if (hook_fired.exchange(true))
            return;
        std::unique_lock<std::mutex> lk(m);
        entered = true;
        cv.notify_all();
        cv.wait(lk, [&] { return release; });
    });

    auto fut = std::async(std::launch::async, [&]() -> std::string
    {
        try { store->dropRef(ns, "x"); return "committed"; }
        catch (const DB::Exception & e) { return e.message(); }
    });
    { std::unique_lock<std::mutex> lk(m); cv.wait(lk, [&] { return entered; }); }   /// leader parked mid-flush

    /// The remount completes while the leader is parked (the quiesce does not wait for leaders); it marks
    /// the table superseded and re-arms the fence.
    fenceOutRefMount(*backend, layout.mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());

    /// Unpark: the leader resumes, re-checks the flag before allocating, and fails closed.
    { std::lock_guard<std::mutex> lk(m); release = true; }
    cv.notify_all();

    ASSERT_EQ(fut.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the superseded leader hung instead of failing closed";
    const std::string result = fut.get();
    EXPECT_NE(result.find("superseded by a self-remount"), std::string::npos)
        << "expected a superseded fail-closed, got: " << result;

    /// No new ref-log object was created: the greatest durable log id is unchanged.
    const auto greatest_after = listGreatestLogIdForTest(*backend, layout, ns);
    ASSERT_TRUE(greatest_after.has_value());
    EXPECT_EQ(*greatest_after, *greatest_before)
        << "a superseded leader must allocate no id and PUT no object";
}

/// ===================================================================================
/// Task 11: namespace removal (spec §Namespace Removal)
/// ===================================================================================

/// A catalog write from outside turns the row `Removing` while a writer is past its admission. The writer
/// commits; GC then neither erases the row nor deletes the table's data, and the next admission that reads
/// the row refuses.
TEST(CASRefWriterNamespaceRemoval, RowTurnedRemovingUnderAnOpenLaneKeepsItsAppends)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPoolWithConfig(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_stuck_removal_rounds = 1});
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removing_under_open_lane"};
    publishEmptyPart(store, ns, "existing");
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);

    DB::Cas::tests::ManualBarrier park;
    std::atomic<bool> parked_once{false};
    SCOPE_EXIT({ store->setRefPreCarveHookForTest(nullptr); });
    std::future<ManifestId> writer;
    SCOPE_EXIT({ park.release(); });

    store->setRefPreCarveHookForTest([&]
    {
        if (!parked_once.exchange(true))
            park.arriveAndWait();
    });
    const String payload = "late-blob-body";
    const BlobRef blob = DB::Cas::tests::idOf(payload);
    writer = std::async(std::launch::async, [&]
    {
        ManifestEntry entry;
        entry.path = "data.bin";
        entry.placement = EntryPlacement::Blob;
        entry.ref = blob;
        entry.blob_size = payload.size();
        auto build = startBuildFor(store, ns, "late");
        const ManifestId id = build->stageManifest({entry});
        build->precommitAdd(ns, "late", id);
        build->putBlob(blob, BlobSource::fromString(payload));
        build->promote(ns, "late", build->buildId(), id);
        return id;
    });

    park.waitUntilArrived();
    rewriteCatalogRow(backend, layout, ns, CatalogEntry{
        .ns = ns, .state = NsState::Removing, .incarnation = life.incarnation, .removal_started_round = 0});
    park.release();

    ASSERT_EQ(writer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const ManifestId late_id = writer.get();
    ASSERT_TRUE(store->resolveRef(ns, "late"));

    const std::vector<RefTxnId> logs = listLogIdsForTest(*backend, layout, ns);
    const auto stuck = ProfileEvents::global_counters[ProfileEvents::CASGCStuckRemovals];
    Gc gc(store, UInt128{1});
    for (int i = 0; i < 12; ++i)
        EXPECT_TRUE(gc.runRegularRound().acquired_lease);
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    NamespaceJanitor(requests, layout, 100).runOnePage(false, [] { return true; });

    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Removing);
    EXPECT_TRUE(readOf(backend, layout.refCkptKey(life)));
    EXPECT_EQ(listLogIdsForTest(*backend, layout, ns), logs);
    EXPECT_TRUE(readOf(backend, layout.manifestKey(late_id)));
    EXPECT_TRUE(readOf(backend, layout.blobKey(blob)));
    EXPECT_GT(ProfileEvents::global_counters[ProfileEvents::CASGCStuckRemovals], stuck);
    /// The GC rounds read the row as `Removing` and closed this pool's runtime.
    EXPECT_FALSE(store->resolveRef(ns, "late"));

    fenceOutRefMount(*backend, layout.mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing in the catalog", [&]
    {
        store->updateRefPublishedAt(ns, "late", [](RefPublishedAtUpdate & update) { update.published_at_ms = 17; });
    });
    EXPECT_FALSE(store->resolveRef(ns, "late"));
    EXPECT_TRUE(readOf(backend, layout.manifestKey(late_id)));
}

/// dropNamespace's ONE body transaction names an exact removal for every committed ref AND every
/// dangling precommit, with `remove_namespace` as the FINAL op -- never any other shape.
TEST(CASRefWriterNamespaceRemoval, TxnNamesEveryOwnerThenRemoveNamespace)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/remove_shape"};

    publishEmptyPart(store, ns, "committed_1");
    publishEmptyPart(store, ns, "committed_2");
    /// One precommit left dangling (never promoted) so the removal txn must ALSO name it.
    auto build = startBuildFor(store, ns, "dangling");
    const ManifestId dangling_id = build->stageManifest({});
    build->precommitAdd(ns, "dangling", dangling_id);

    store->dropNamespace(ns);

    /// The newest `_log/` object for `ns` is the removal transaction.
    std::optional<RefTxnId> newest_log;
    {
        String cursor;
        for (;;)
        {
            const ListPage page = listForTest(backend, layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)), cursor, 1000);
            for (const ListedKey & lk : page.keys)
            {
                const auto parsed = layout.parseRefObjectKey(lk.key);
                if (parsed && parsed->life_id == DB::Cas::tests::fixture::fixtureLife(ns).incarnation && parsed->kind == RefObjectKind::Log
                    && (!newest_log || *newest_log < parsed->txn_id))
                    newest_log = parsed->txn_id;
            }
            if (page.next_cursor.empty())
                break;
            cursor = page.next_cursor;
        }
    }
    ASSERT_TRUE(newest_log.has_value());
    const auto got = readOf(backend, layout.refLogKey(DB::Cas::tests::fixture::fixtureLife(ns), *newest_log));
    ASSERT_TRUE(got.has_value());
    const RefLogTxn removal_txn = decodeRefLogTxn(openObject(FormatId::RefLog, got->bytes), ns.string(), *newest_log);

    ASSERT_FALSE(removal_txn.ops.empty());
    EXPECT_EQ(removal_txn.ops.back().kind, RefOpKind::RemoveNamespace);
    size_t owner_removals = 0;
    for (size_t i = 0; i + 1 < removal_txn.ops.size(); ++i)
    {
        const RefOp & op = removal_txn.ops[i];
        EXPECT_EQ(op.kind, RefOpKind::OwnerTransition);
        EXPECT_TRUE(op.old_binding.has_value());
        EXPECT_FALSE(op.new_binding.has_value());
        ++owner_removals;
    }
    EXPECT_EQ(owner_removals, 3u) << "2 committed + 1 dangling precommit";
}

/// The terminal transaction is the only durable removal record. Generation 7 never publishes a
/// terminal `Removed` snapshot; the ordinary cleanup/janitor paths own old immutable stream debris.
TEST(CASRefWriterNamespaceRemoval, RemovalPublishesTerminalLogWithoutTerminalSnapshot)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/remove_snapshot"};

    publishEmptyPart(store, ns, "a");
    const auto snapshot_before = store->newestPublishedSnapshotIdForTest(ns);
    store->dropNamespace(ns);

    EXPECT_EQ(store->newestPublishedSnapshotIdForTest(ns), snapshot_before)
        << "removal must not publish a terminal snapshot";
    EXPECT_GT(store->tailSinceSnapshotCountForTest(ns), 0u)
        << "the terminal transaction remains ordinary immutable stream work until GC folds it";

    size_t terminal_logs = 0;
    for (const ListedKey & listed : listForTest(backend, layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)), "", 1000).keys)
    {
        const auto parsed = layout.parseRefObjectKey(listed.key);
        if (!parsed || parsed->kind != RefObjectKind::Log)
            continue;
        const auto got = readOf(backend, listed.key);
        ASSERT_TRUE(got.has_value());
        const RefLogTxn txn = decodeRefLogTxn(openObject(FormatId::RefLog, got->bytes), ns.string(), parsed->txn_id);
        if (!txn.ops.empty() && txn.ops.back().kind == RefOpKind::RemoveNamespace)
            ++terminal_logs;
    }
    EXPECT_EQ(terminal_logs, 1u);
}

/// `flushRefBatch`'s per-item
/// validation previously previewed each op as its OWN single-op trial transaction, so a
/// whole-transaction-shape rule ("remove_namespace must be the FINAL op") trivially passed on every
/// singleton slice regardless of an item's REAL combined shape -- a malformed item would only have
/// been caught by the post-persist apply, AFTER its transaction object was already durable (bricking
/// the table on every future recovery and permanently wedging this table's lane). Drives
/// `appendRefOps` directly with a deliberately malformed multi-op item (remove_namespace not last) to
/// prove the whole-item shape check now rejects it BEFORE any backend object is created.
TEST(CASRefWriterNamespaceRemoval, MalformedShapeWithRemoveNamespaceNotFinalRejectedBeforeAnyCreate)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/malformed_shape"};
    publishEmptyPart(store, ns, "a");   /// births the table so the malformed item isn't ALSO rejected
                                        /// for the unrelated reason "namespace_birth was needed first"

    const uint64_t put_before = backend->putTotal();
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        store->appendRefOps(ns, MutationScope::wholeShard(),
            [](const RefTableState &) -> std::vector<RefOp>
            {
                RefOp remove_ns_1;
                remove_ns_1.kind = RefOpKind::RemoveNamespace;
                RefOp remove_ns_2;
                remove_ns_2.kind = RefOpKind::RemoveNamespace;
                return {remove_ns_1, remove_ns_2};   /// remove_namespace NOT the final op -- malformed
            },
            /// Deliberately mislabel the malformed terminal as an ordinary mutation: this bypasses
            /// the public removal-capability preflight and proves the txn-wide shape check itself
            /// rejects the object before the later capability check or any backend mutation.
            RootMutationOrigin::Writer, RootMutationKind::Publish);
    });

    EXPECT_EQ(backend->putTotal(), put_before) << "the malformed shape must be rejected before any object is created";
    ASSERT_TRUE(store->resolveRef(ns, "a").has_value()) << "the malformed attempt left no trace on the table";
}

/// A caller cannot turn the generic append surface into a second namespace-removal capability, even
/// when it disguises terminal operations as an ordinary mutation kind. Only `dropNamespace` may carry
/// the exact runtime ownership established by the durable `Live -> Removing` transition.
TEST(CASRefWriterNamespaceRemoval, GenericAppendCannotWriteTerminalWhileCatalogIsLive)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/unauthorized_terminal"};
    publishEmptyPart(store, ns, "owned");
    const CatalogEntry live = catalogEntryOrThrow(backend, layout, ns);
    ASSERT_EQ(live.state, NsState::Live);
    const auto greatest_before = listGreatestLogIdForLifeForTest(
        *backend, layout, NamespaceLifeId::fromCatalogEntry(ns, live.incarnation));
    ASSERT_TRUE(greatest_before);

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        store->appendRefOps(ns, MutationScope::wholeShard(),
            [](const RefTableState & state) -> std::vector<RefOp>
            {
                std::vector<RefOp> ops;
                for (const auto [ref_name, row] : state.getCommitted())
                {
                    RefOp remove_owner;
                    remove_owner.kind = RefOpKind::OwnerTransition;
                    remove_owner.old_binding = RefOwnerBinding{
                        RefOwnerKind::Committed, ref_name, row.manifest_ref};
                    ops.push_back(std::move(remove_owner));
                }
                RefOp terminal;
                terminal.kind = RefOpKind::RemoveNamespace;
                ops.push_back(terminal);
                return ops;
            },
            RootMutationOrigin::Writer, RootMutationKind::Publish,
            /*skip_stale_precommit_sweep=*/true);
    });

    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns), live);
    EXPECT_EQ(listGreatestLogIdForLifeForTest(
        *backend, layout, NamespaceLifeId::fromCatalogEntry(ns, live.incarnation)), greatest_before)
        << "an unauthorized terminal must allocate no id and create no ref-log object";
    EXPECT_TRUE(store->resolveRef(ns, "owned"));
}

/// The public generic surface must reject the terminal-capable operation kind before resolving or
/// creating a life. Otherwise an absent name can acquire a catalog row and checkpoint before the
/// internal terminal capability check rejects the actual operations.
TEST(CASRefWriterNamespaceRemoval, GenericTerminalOnAbsentNamePerformsZeroDurableMutation)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/absent_unauthorized_terminal"};
    const CasRefCatalog::Snapshot catalog_before = readCatalogForTest(backend, store->layout());

    backend->resetCounts();
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        store->appendRefOps(ns, MutationScope::wholeShard(),
            [](const RefTableState &) -> std::vector<RefOp>
            {
                RefOp terminal;
                terminal.kind = RefOpKind::RemoveNamespace;
                return {terminal};
            },
            RootMutationOrigin::Writer, RootMutationKind::DropNamespace,
            /*skip_stale_precommit_sweep=*/true);
    });

    EXPECT_EQ(backend->putTotal(), 0u);
    EXPECT_EQ(backend->putOverwriteTotal(), 0u);
    EXPECT_EQ(backend->writeTotal(), 0u);
    EXPECT_EQ(backend->deleteTotal(), 0u);
    const CasRefCatalog::Snapshot catalog_after = readCatalogForTest(backend, store->layout());
    EXPECT_EQ(tokenText(catalog_after.etag), tokenText(catalog_before.etag));
    EXPECT_EQ(catalog_after.catalog, catalog_before.catalog);
    EXPECT_FALSE(store->refTableLifeForTest(ns));
}

/// A namespace file births a catalog life and checkpoint without necessarily creating a ref stream.
/// Removing that table must still publish terminal evidence and let GC retire the catalog row.
TEST(CASRefWriterNamespaceRemoval, CatalogedNamespaceFilesOnlyLifeCompletesRemoval)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.gc_fold_max_defer_rounds = 0;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/files_only"};
    const NamespaceLifeId life = store->namespaceLife(ns);
    store->putNamespaceFile(life, "format_version.txt", "1\n");
    ASSERT_TRUE(listForTest(backend, layout.namespaceStreamPrefix(life), "", 100).keys.empty());
    ASSERT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);

    EXPECT_NO_THROW(store->dropNamespace(ns));
    ASSERT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Removing);

    const ListPage terminal_page = listForTest(backend, layout.namespaceStreamPrefix(life), "", 100);
    ASSERT_EQ(terminal_page.keys.size(), 1u);
    const auto parsed = layout.parseRefObjectKey(terminal_page.keys.front().key);
    ASSERT_TRUE(parsed);
    const auto terminal_body = readOf(backend, terminal_page.keys.front().key);
    ASSERT_TRUE(terminal_body);
    const RefLogTxn terminal = decodeRefLogTxn(
        openObject(FormatId::RefLog, terminal_body->bytes), ns.string(), parsed->txn_id);
    ASSERT_EQ(terminal.ops.size(), 2u);
    EXPECT_EQ(terminal.ops[0].kind, RefOpKind::NamespaceBirth);
    EXPECT_EQ(terminal.ops[1].kind, RefOpKind::RemoveNamespace);

    Gc gc(store, UInt128{181});
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);
    (void)runRegularRoundReclaiming(gc);
    const RefCatalog after = readCatalogForTest(backend, layout).catalog;
    EXPECT_TRUE(std::none_of(after.entries.begin(), after.entries.end(), [&](const CatalogEntry & entry)
    {
        return entry.ns == ns;
    }));
}

/// If the first catalog read after closing the positive lane fails, the catch-side authoritative read
/// is still allowed to prove the exact original `Live` row and reopen admission.
TEST(CASRefWriterNamespaceRemoval, PredurableCatalogReadFailureReopensExactLiveLane)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/predurable_read_failure"};
    publishEmptyPart(store, ns, "owned");
    const CatalogEntry live = catalogEntryOrThrow(backend, layout, ns);

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_gets_before_fault = 1;   /// initial discovery succeeds; post-close observation fails
    backend->catalog_get_fault_count = 1;
    EXPECT_THROW(store->dropNamespace(ns), std::runtime_error);
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns), live);

    EXPECT_NO_THROW(store->updateRefPublishedAt(ns, "owned", [](RefPublishedAtUpdate & update)
    {
        update.published_at_ms = 17;
    })) << "a fresh exact Live observation must reopen the lane after a pre-durable failure";
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);
}

namespace
{

/// Every catalog CAS throws as if its response were lost, so the removal ends with an unknown outcome
/// while the row stays `Live`.
void dropWithAmbiguousCatalogWrite(
    const std::shared_ptr<RefWriterTestBackend> & backend, const PoolPtr & store, const RootNamespace & ns,
    RefWriterTestBackend::CatalogCasFault fault = RefWriterTestBackend::CatalogCasFault::ThrowUncommitted)
{
    backend->catalog_fault_key = store->layout().refCatalogKey();
    backend->catalog_cas_fault = fault;
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { store->dropNamespace(ns); });
    EXPECT_TRUE(backend->catalog_cas_fault_fired) << "the ambiguous catalog write was never reached";
    if (fault != RefWriterTestBackend::CatalogCasFault::HoldUncommitted)
        backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::None;
    EXPECT_EQ(catalogEntryOrThrow(backend, store->layout(), ns).state, NsState::Live);
}

void updatePublishedAt(const PoolPtr & store, const RootNamespace & ns)
{
    store->updateRefPublishedAt(ns, "owned", [](RefPublishedAtUpdate & update)
    {
        update.published_at_ms = 17;
    });
}

size_t catalogWritesInJournal(const std::shared_ptr<RefWriterTestBackend> & backend, const Layout & layout)
{
    const String catalog_write = "CAS " + layout.refCatalogKey();
    const std::vector<String> journal = backend->requestJournal();
    return static_cast<size_t>(std::count(journal.begin(), journal.end(), catalog_write));
}

/// A pinned lane names the possible late write; a lane that is merely Removing names the removal.
void expectPositiveLaneClosed(const PoolPtr & store, const RootNamespace & ns)
{
    expectThrowsCodeWithMessage(
        DB::ErrorCodes::NETWORK_ERROR, "a removal write may still land", [&] { updatePublishedAt(store, ns); });
}

}

/// An ambiguous `Live -> Removing` write can still land after the call gave up, so one read showing
/// `Live` must not reopen the positive lane: a later landing would turn the row `Removing` under an open lane.
/// The backend keeps the write and applies it on release, after the removal call has returned.
TEST(CASRefWriterNamespaceRemoval, AmbiguousBeginRemovingKeepsTheWriteLaneClosed)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/ambiguous_begin_removing"};
    publishEmptyPart(store, ns, "owned");

    dropWithAmbiguousCatalogWrite(backend, store, ns, RefWriterTestBackend::CatalogCasFault::HoldUncommitted);
    const auto retry_later_before = ProfileEvents::global_counters[ProfileEvents::CASRetryLater];
    expectPositiveLaneClosed(store, ns);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASRetryLater] - retry_later_before, 1);

    ASSERT_TRUE(backend->releaseHeldCatalogWrite()) << "the kept write must still apply";
    EXPECT_EQ(catalogEntryOrThrow(backend, store->layout(), ns).state, NsState::Removing);
    /// The refusal reads the row as `Removing`, which resolves the write that may have landed.
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing in the catalog", [&] { updatePublishedAt(store, ns); });

    /// Creation resolves the namespace life through a different refusal site than a ref mutation does.
    expectThrowsCodeWithMessage(
        DB::ErrorCodes::NETWORK_ERROR, "is Removing in the catalog", [&] { (void)store->namespaceLife(ns); });

    EXPECT_NO_THROW(store->dropNamespace(ns)) << "a retried removal completes";
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// A failure after the lane closed but before the removal's error handler is armed sent nothing,
/// so it must not leave a `Live` lane closed.
TEST(CASRefWriterNamespaceRemoval, ThrowDuringRemovalSetupCannotStrandLiveLane)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/throw_during_removal_setup"};
    publishEmptyPart(store, ns, "owned");

    store->setRemovalAttemptHookForTest([] { throw std::runtime_error("setup failed"); });
    SCOPE_EXIT({ store->setRemovalAttemptHookForTest({}); });
    EXPECT_THROW(store->dropNamespace(ns), std::runtime_error);
    store->setRemovalAttemptHookForTest({});

    EXPECT_NO_THROW(updatePublishedAt(store, ns)) << "the lane of a Live namespace must be open again";
    EXPECT_EQ(catalogEntryOrThrow(backend, store->layout(), ns).state, NsState::Live);
    EXPECT_NO_THROW(store->dropNamespace(ns));
}

namespace
{

struct StoppedRemovalRun
{
    int failed_catalog_reads = 0;
    int catalog_reads_after_failure = 0;
};

/// A removal that fails before it sends anything, whose reopen proof's first catalog read fails. The owner
/// stops in the backoff after that failure, where `in_backoff` runs as well.
StoppedRemovalRun runStoppedRemovalBeforeSend(const std::shared_ptr<RefWriterTestBackend> & backend, const PoolPtr & store,
                                              const RootNamespace & ns, const std::function<void()> & in_backoff = {})
{
    const String catalog_key = store->layout().refCatalogKey();
    std::atomic<bool> fail_next_catalog_read{false};
    std::atomic<int> failed_catalog_reads{0};
    std::atomic<int> catalog_reads_after_failure{0};
    backend->read_observer = [&](const String & key)
    {
        if (key != catalog_key)
            return;
        if (fail_next_catalog_read.exchange(false))
        {
            ++failed_catalog_reads;
            throw Poco::TimeoutException("the reopen proof's first catalog read is lost");
        }
        if (failed_catalog_reads.load() > 0)
            ++catalog_reads_after_failure;
    };
    SCOPE_EXIT({ backend->read_observer = {}; });

    std::thread owner_thread([&]
    {
        std::optional<DB::ThreadStatus> thread_status;
        thread_status.emplace();
        DB::Cas::tests::CasKillableQuery query(getContext().context);
        store->setCasRetrySleepForTest([&](uint64_t)
        {
            if (failed_catalog_reads.load() > 0 && !query.status->isKilled())
            {
                query.kill();
                if (in_backoff)
                    in_backoff();
            }
        });
        store->setRemovalAttemptHookForTest([&]
        {
            fail_next_catalog_read = true;
            throw std::runtime_error("removal setup failed before any send");
        });
        EXPECT_THROW(store->dropNamespace(ns), std::runtime_error);
        EXPECT_TRUE(query.status->isKilled()) << "the owner stopped during the reopen proof";
        store->setRemovalAttemptHookForTest({});
        store->setCasRetrySleepForTest({});
    });
    owner_thread.join();
    return {failed_catalog_reads.load(), catalog_reads_after_failure.load()};
}

}

/// The guard's reopen proof is owed to the closed lane: a removal that fails before it sends anything
/// reopens a proven `Live` lane even when its owner stops during the backoff after a failed first read.
/// Owed work does not widen the reopen: a possible late write or a lost lease still keeps the lane closed.
TEST(CASRefWriterNamespaceRemoval, StoppedRemovalBeforeSendReopensProvenLiveLane)
{
    {
        SCOPED_TRACE("exact Live");
        auto backend = std::make_shared<RefWriterTestBackend>();
        auto store = openPool(backend, wedgeTestBudget());
        const RootNamespace ns{"srv1/stopped_removal_before_send"};
        publishEmptyPart(store, ns, "owned");

        const StoppedRemovalRun run = runStoppedRemovalBeforeSend(backend, store, ns);

        EXPECT_EQ(run.failed_catalog_reads, 1);
        EXPECT_EQ(run.catalog_reads_after_failure, 1) << "the failed proof read was reissued once";
        EXPECT_EQ(catalogEntryOrThrow(backend, store->layout(), ns).state, NsState::Live);
        EXPECT_NO_THROW(updatePublishedAt(store, ns)) << "the proven Live lane must be open again";
    }
    {
        SCOPED_TRACE("possible late write");
        auto backend = std::make_shared<RefWriterTestBackend>();
        auto store = openPool(backend, wedgeTestBudget());
        auto clock = VirtualRetryClock::installOn(store);
        const RootNamespace ns{"srv1/stopped_removal_after_ambiguous_write"};
        publishEmptyPart(store, ns, "owned");
        dropWithAmbiguousCatalogWrite(backend, store, ns);

        const StoppedRemovalRun run = runStoppedRemovalBeforeSend(backend, store, ns);

        EXPECT_EQ(run.failed_catalog_reads, 1);
        EXPECT_EQ(run.catalog_reads_after_failure, 1) << "the owed proof read was reissued";
        EXPECT_EQ(catalogEntryOrThrow(backend, store->layout(), ns).state, NsState::Live);
        expectPositiveLaneClosed(store, ns);
    }
    {
        SCOPED_TRACE("lease loss");
        auto backend = std::make_shared<RefWriterTestBackend>();
        /// Moves the mount's clock past its lease deadline and back, so the lane stays observable afterwards.
        auto lease_clock_offset = std::make_shared<std::atomic<uint64_t>>(0);
        PoolConfig config;
        config.cas_request_budget = wedgeTestBudget();
        config.boot_ms_fn = [lease_clock_offset] { return Pool::bootMs() + lease_clock_offset->load(); };
        auto store = openPoolWithConfig(backend, config);
        const RootNamespace ns{"srv1/stopped_removal_lease_loss"};
        publishEmptyPart(store, ns, "owned");
        const uint64_t past_the_lease = 10 * static_cast<uint64_t>(store->poolConfig().mount_lease_ttl_ms.count());

        const StoppedRemovalRun run = runStoppedRemovalBeforeSend(backend, store, ns, [&]
        {
            lease_clock_offset->store(past_the_lease);
        });
        lease_clock_offset->store(0);

        EXPECT_EQ(run.failed_catalog_reads, 1);
        EXPECT_EQ(run.catalog_reads_after_failure, 0) << "the expired lease refused the reissue";
        EXPECT_EQ(catalogEntryOrThrow(backend, store->layout(), ns).state, NsState::Live);
        /// The refusal of a closed lane with no possible late write and no observed `Removing` row.
        expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing: creation waits",
            [&] { updatePublishedAt(store, ns); });
    }
}

/// Warm `namespaceLife` checks admission first: with an expired generation it reports the fence verdict
/// and leaves the lane unchanged, also when its owner stopped.
TEST(CASRefWriter, WarmNamespaceLifeExpiredGenerationReturnsFenceVerdict)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/warm_life_expired_generation"};
    publishEmptyPart(store, ns, "owned");
    const uint64_t runtime = store->refTableRuntimeIdentityForTest(ns);
    const RefLaneState lane = store->laneStateForTest(ns);
    DB::Cas::tests::rearmMountFenceAfterAnomalyForTest(store);

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "no longer admitted", [&] { (void)store->namespaceLife(ns); });

    std::thread stopped_owner([&]
    {
        std::optional<DB::ThreadStatus> thread_status;
        thread_status.emplace();
        DB::Cas::tests::CasKillableQuery query(getContext().context);
        query.kill();
        expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "no longer admitted", [&] { (void)store->namespaceLife(ns); });
    });
    stopped_owner.join();

    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), runtime);
    EXPECT_EQ(store->laneStateForTest(ns), lane);
}

/// A warm read refused for lack of lease time counts as a refused read, a write-path admission as a refused
/// write, and an admitted operation counts neither.
TEST(CASRefWriter, AdmissionRefusalsAreCountedByKind)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/refusal_counters"};
    publishEmptyPart(store, ns, "owned");
    const auto reads = [] { return global_counters[ProfileEvents::CASAdmissionRefusedReads]; };
    const auto writes = [] { return global_counters[ProfileEvents::CASAdmissionRefusedWrites]; };

    const auto reads_before_admitted = reads();
    const auto writes_before_admitted = writes();
    EXPECT_NO_THROW((void)store->listRefs(ns));
    EXPECT_NO_THROW((void)store->namespaceLife(ns));
    EXPECT_EQ(reads(), reads_before_admitted);
    EXPECT_EQ(writes(), writes_before_admitted);

    store->setMountDeadline(store->bootMsNow() + 1);

    const auto reads_before = reads();
    const auto writes_before = writes();
    try
    {
        (void)store->listRefs(ns);
        ADD_FAILURE() << "expected DB::Exception";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
        const String message = e.message();
        EXPECT_NE(message.find("reads and writes of this disk are refused until the mount lease renewal is confirmed"), String::npos)
            << message;
    }
    EXPECT_EQ(reads(), reads_before + 1);
    EXPECT_EQ(writes(), writes_before);

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "no longer admitted", [&] { (void)store->namespaceLife(ns); });
    EXPECT_EQ(reads(), reads_before + 1);
    EXPECT_EQ(writes(), writes_before + 1);
    store->setMountDeadline(store->bootMsNow() + 600'000);
}

/// A refusal after the mount lease was re-armed is counted by kind like one for lack of lease time.
TEST(CASRefWriter, AdmissionRefusalsAfterALostFenceAreCountedByKind)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/refusal_counters_fence"};
    publishEmptyPart(store, ns, "owned");
    const auto reads = [] { return global_counters[ProfileEvents::CASAdmissionRefusedReads]; };
    const auto writes = [] { return global_counters[ProfileEvents::CASAdmissionRefusedWrites]; };

    DB::Cas::tests::rearmMountFenceAfterAnomalyForTest(store);
    const auto reads_before = reads();
    const auto writes_before = writes();
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "re-armed", [&] { (void)store->listRefs(ns); });
    EXPECT_EQ(reads(), reads_before + 1);
    EXPECT_EQ(writes(), writes_before);

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "re-armed", [&] { (void)store->namespaceLife(ns); });
    EXPECT_EQ(reads(), reads_before + 1);
    EXPECT_EQ(writes(), writes_before + 1);
}

/// A read of a table that is not loaded yet is refused by the request engine on its own catalog request, not at the
/// admission check, so it fails without counting.
TEST(CASRefWriter, ColdReadRefusedByTheRequestEngineIsNotCounted)
{
    using ProfileEvents::global_counters;
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/refusal_counters_cold"};
    const auto reads = [] { return global_counters[ProfileEvents::CASAdmissionRefusedReads]; };
    const auto writes = [] { return global_counters[ProfileEvents::CASAdmissionRefusedWrites]; };

    store->setMountDeadline(store->bootMsNow() + 1);
    const auto reads_before = reads();
    const auto writes_before = writes();
    EXPECT_ANY_THROW((void)store->listRefs(ns));
    EXPECT_EQ(reads(), reads_before);
    EXPECT_EQ(writes(), writes_before);
    store->setMountDeadline(store->bootMsNow() + 600'000);
}

/// A read refused for lack of lease time promises a retry; one refused after the lease was lost or re-armed does not.
TEST(CASRefWriter, RefusedReadSaysWhetherARetryHelps)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/refused_read_message"};
    publishEmptyPart(store, ns, "owned");

    const auto refusal = [&]
    {
        try
        {
            (void)store->namespaceLife(ns);
        }
        catch (const DB::Exception & e)
        {
            EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
            return String(e.message());
        }
        ADD_FAILURE() << "expected DB::Exception";
        return String();
    };

    store->setMountDeadline(store->bootMsNow() + 1);
    const String short_lease = refusal();
    EXPECT_NE(short_lease.find("no longer admitted"), String::npos) << short_lease;
    EXPECT_NE(short_lease.find("too little time left"), String::npos) << short_lease;
    EXPECT_NE(short_lease.find("reads and writes of this disk"), String::npos) << short_lease;
    EXPECT_NE(short_lease.find("retry the query"), String::npos) << short_lease;
    store->setMountDeadline(store->bootMsNow() + 600'000);

    DB::Cas::tests::rearmMountFenceAfterAnomalyForTest(store);
    const String rearmed = refusal();
    EXPECT_NE(rearmed.find("no longer admitted"), String::npos) << rearmed;
    EXPECT_NE(rearmed.find("re-armed"), String::npos) << rearmed;
    EXPECT_NE(rearmed.find("detached or replaced"), String::npos) << rearmed;
    EXPECT_NE(rearmed.find("SYSTEM CAS FORGET"), String::npos) << rearmed;
    EXPECT_NE(rearmed.find("`system.cas_disks`"), String::npos) << rearmed;
    EXPECT_EQ(rearmed.find("retry the query"), String::npos) << "a refusal after a lost lease must not promise a retry: " << rearmed;
}

/// The guard must not reopen after an earlier ambiguous `Live -> Removing` send: that write may still land.
TEST(CASRefWriterNamespaceRemoval, ThrowDuringRemovalSetupAfterAmbiguousWriteKeepsTheLaneClosed)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/throw_in_setup_after_ambiguous_write"};
    publishEmptyPart(store, ns, "owned");

    dropWithAmbiguousCatalogWrite(backend, store, ns);

    store->setRemovalAttemptHookForTest([] { throw std::runtime_error("setup failed"); });
    SCOPE_EXIT({ store->setRemovalAttemptHookForTest({}); });
    EXPECT_THROW(store->dropNamespace(ns), std::runtime_error);
    store->setRemovalAttemptHookForTest({});
    expectPositiveLaneClosed(store, ns);

    EXPECT_NO_THROW(store->dropNamespace(ns)) << "a retried removal completes";
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// The uncertainty outlives the call that created it: a retried removal that fails before it sends
/// anything, then sees an unchanged `Live` row, must not reopen the lane.
TEST(CASRefWriterNamespaceRemoval, FailedRetryAfterAmbiguousBeginRemovingDoesNotReopenTheLane)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/ambiguous_then_failed_retry"};
    publishEmptyPart(store, ns, "owned");

    dropWithAmbiguousCatalogWrite(backend, store, ns);

    backend->catalog_gets_before_fault = 1;   /// the retry's initial discovery passes; its post-close read fails
    backend->catalog_get_fault_count = 1;
    EXPECT_THROW(store->dropNamespace(ns), std::runtime_error);
    expectPositiveLaneClosed(store, ns);

    EXPECT_NO_THROW(store->dropNamespace(ns));
}

/// A fresh runtime would start with the lane open, so cache pressure must not evict the runtime that
/// keeps it closed.
TEST(CASRefWriterNamespaceRemoval, AmbiguousBeginRemovingSurvivesRefTableEviction)
{
    const CasRequestBudget budget = wedgeTestBudget();
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPoolWithConfig(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .cas_request_budget = budget, .ref_table_cache_bytes = 1});
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/ambiguous_then_evicted"};
    publishEmptyPart(store, ns, "owned");

    dropWithAmbiguousCatalogWrite(backend, store, ns);
    publishEmptyPart(store, RootNamespace{"srv1/other_a"}, "y");
    publishEmptyPart(store, RootNamespace{"srv1/other_b"}, "z");

    EXPECT_TRUE(store->refTableCachedForTest(ns)) << "the closed runtime must stay resident";
    expectPositiveLaneClosed(store, ns);

    /// The pinned runtime cannot be evicted, so the budget stays exceeded; a further namespace must still
    /// load and accept a write.
    const RootNamespace later{"srv1/other_c"};
    EXPECT_NO_THROW(publishEmptyPart(store, later, "w"));
    EXPECT_TRUE(store->resolveRef(later, "w").has_value());
    EXPECT_TRUE(store->refTableCachedForTest(ns));
    EXPECT_NO_THROW(store->dropNamespace(ns));
}

/// Upper bound on the virtual time a request may spend after it starts: its own window, one backoff draw
/// the pace does not consult the deadline for (the cap of `Retry::backoff`), and slack for the virtual
/// clock's extra millisecond per pause.
const uint64_t kMaxBackoffDrawMs = 5000;
const uint64_t kVirtualClockPauseSlackMs = 100;
const uint64_t kOneWindowPlusBackoffMs
    = kDefaultRequestWindowMs + kMaxBackoffDrawMs + kVirtualClockPauseSlackMs;

/// An ambiguous `Live -> Removing` write that the resolve read finds landed leaves nothing unresolved:
/// the runtime is evictable and a refusal names `Removing`, not a write that may still land. The kept
/// write is applied just before the resolve read.
TEST(CASRefWriterNamespaceRemoval, ResolveReadProvingRemovingLeavesNoUnresolvedWrite)
{
    const CasRequestBudget budget = wedgeTestBudget();
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPoolWithConfig(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .cas_request_budget = budget, .ref_table_cache_bytes = 1});
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/resolve_read_proves_removing"};
    publishEmptyPart(store, ns, "owned");

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::HoldUncommitted;
    /// Inside the loop every catalog read follows a catalog write, so the resolve read in the catch is the first
    /// catalog read whose previous catalog request is also a read. A pause can separate the two: after its last
    /// pause the loop may give up without sending anything.
    std::optional<uint64_t> released_at_ms;
    bool applied_by_resolve_read = false;
    backend->read_observer = [&](const String & key)
    {
        if (key != layout.refCatalogKey() || !backend->catalog_cas_fault_fired || applied_by_resolve_read)
            return;
        /// The journal already ends with this read.
        const std::vector<String> journal = backend->requestJournal();
        const auto previous = std::find_if(std::next(journal.rbegin()), journal.rend(),
            [&](const String & request) { return request.ends_with(" " + key); });
        if (previous == journal.rend() || *previous != "GET " + key)
            return;
        applied_by_resolve_read = true;
        released_at_ms = clock->nowMs();
        backend->releaseHeldCatalogWrite();
    };
    /// Wedge the terminal append so the runtime stays between `Removing` and the terminal transaction.
    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    const uint64_t drop_started_ms = clock->nowMs();
    driveToTheWedge(*clock, *backend, [&] { store->dropNamespace(ns); });
    backend->read_observer = nullptr;

    ASSERT_TRUE(applied_by_resolve_read) << "the kept write was never applied before the resolve read";
    ASSERT_TRUE(released_at_ms.has_value());
    /// The loop keeps deciding until its window is nearly spent: the last decision's read and write each need an
    /// envelope, so the release lands no earlier than that much before the window's end. An earlier release came
    /// from a read inside the loop.
    const uint64_t next_decision_reservation_ms = 2 * store->mountRequests().attemptReservationMs();
    EXPECT_GE(*released_at_ms - drop_started_ms,
              kDefaultRequestWindowMs - kMaxBackoffDrawMs - next_decision_reservation_ms)
        << "the kept write was released inside the transition's retry loop, before it gave up; "
           "the resolve read in the catch was not what applied it";
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Removing);
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing", [&] { updatePublishedAt(store, ns); });

    EXPECT_NO_THROW(store->dropNamespace(ns)) << "a retried removal completes";
    publishEmptyPart(store, RootNamespace{"srv1/other_a"}, "y");
    publishEmptyPart(store, RootNamespace{"srv1/other_b"}, "z");
    EXPECT_FALSE(store->refTableCachedForTest(ns)) << "nothing may still land, so the runtime is not pinned";
}

/// A retried removal that proves the row `Removing` settles the earlier unanswered write: a refusal
/// then names `Removing`, not a write that may still land. The terminal append is wedged so the retry
/// ends between `Removing` and the terminal transaction.
TEST(CASRefWriterNamespaceRemoval, RetryProvingRemovingClearsTheUnresolvedWrite)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/retry_proves_removing"};
    publishEmptyPart(store, ns, "owned");

    dropWithAmbiguousCatalogWrite(backend, store, ns, RefWriterTestBackend::CatalogCasFault::HoldUncommitted);
    expectPositiveLaneClosed(store, ns);

    ASSERT_TRUE(backend->releaseHeldCatalogWrite()) << "the kept write must still apply";
    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropNamespace(ns); });
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Removing);

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing", [&] { updatePublishedAt(store, ns); });

    EXPECT_NO_THROW(store->dropNamespace(ns)) << "a retried removal completes";
}

/// Two removal attempts on one runtime must not overlap between closing the lane and resolving the
/// transition: otherwise one can reopen the lane before the other has sent its write. The first attempt
/// holds the window open until the second one has made its last request before the gate (its catalog
/// read, seen by the backend while the first is inside), then gives it time to enter.
TEST(CASRefWriterNamespaceRemoval, ConcurrentRemovalAttemptsDoNotOverlapAndKeepTheLaneClosed)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/concurrent_removals"};
    publishEmptyPart(store, ns, "owned");

    std::mutex mutex;
    std::condition_variable cv;
    int entries = 0;
    int inside = 0;
    bool first_inside = false;
    bool first_left = false;
    bool second_read_seen = false;
    bool second_read_seen_in_time = false;
    bool second_entered_after_first_left = false;
    bool overlapped = false;
    store->setRemovalAttemptHookForTest([&]
    {
        std::unique_lock lock(mutex);
        const int my_entry = ++entries;
        if (++inside > 1)
            overlapped = true;
        if (my_entry == 2)
            second_entered_after_first_left = first_left;
        if (my_entry == 1)
            first_inside = true;
        cv.notify_all();
        if (my_entry == 1)
        {
            second_read_seen_in_time = cv.wait_for(lock, std::chrono::seconds(30), [&] { return second_read_seen; });
            cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return overlapped; });
        }
        --inside;
        if (my_entry == 1)
            first_left = true;
        cv.notify_all();
    });
    SCOPE_EXIT({ store->setRemovalAttemptHookForTest({}); });

    /// While the first attempt sits in the hook, a catalog read can only come from the second one.
    backend->read_observer = [&](const String & key)
    {
        if (key != store->layout().refCatalogKey())
            return;
        {
            std::lock_guard lock(mutex);
            if (!first_inside || first_left)
                return;
            second_read_seen = true;
        }
        cv.notify_all();
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    backend->catalog_fault_key = store->layout().refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::ThrowUncommitted;
    const auto drop = [&]
    {
        try
        {
            store->dropNamespace(ns);
        }
        catch (const DB::Exception &) // NOLINT(bugprone-empty-catch)
        {
            /// Both attempts end ambiguously; the lane state is what this test inspects.
        }
    };
    std::thread first(drop);
    {
        std::unique_lock lock(mutex);
        EXPECT_TRUE(cv.wait_for(lock, std::chrono::seconds(30), [&] { return entries > 0; }));
    }
    std::thread second(drop);
    first.join();
    second.join();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::None;

    EXPECT_TRUE(second_read_seen_in_time) << "the second attempt never reached the gate while the first was inside";
    EXPECT_EQ(entries, 2);
    EXPECT_TRUE(second_entered_after_first_left) << "the second attempt entered while the first was still inside";
    EXPECT_FALSE(overlapped) << "two removal attempts were inside the close-to-resolve window at once";
    expectPositiveLaneClosed(store, ns);
    EXPECT_NO_THROW(store->dropNamespace(ns));
}

namespace
{

constexpr auto STOP_WATCHDOG = std::chrono::seconds(30);

/// Keeps a blocker parked until the stopped caller has returned, or until the watchdog fires.
struct StoppedCallerSync
{
    void parkBlocker()
    {
        std::unique_lock lock(mutex);
        blocker_parked = true;
        cv.notify_all();
        cv.wait_for(lock, STOP_WATCHDOG, [&] { return stopped_returned; });
        blocker_left = true;
    }

    bool waitBlockerParked()
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, STOP_WATCHDOG, [&] { return blocker_parked; });
    }

    /// True when the blocker was still parked.
    bool stoppedCallerReturned()
    {
        std::lock_guard lock(mutex);
        stopped_returned = true;
        cv.notify_all();
        return !blocker_left;
    }

    std::mutex mutex;
    std::condition_variable cv;
    bool blocker_parked = false;
    bool stopped_returned = false;
    bool blocker_left = false;
};

template <typename Ready>
bool spinUntil(Ready ready)
{
    const auto deadline = std::chrono::steady_clock::now() + STOP_WATCHDOG;
    while (!ready() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    return ready();
}

}

namespace
{

/// A removal's owner stops while it waits for another removal's attempt.
void runRemovalFollowerStoppedWhileWaiting(StoppedBy owner)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/stopped_removal_follower"};
    publishEmptyPart(store, ns, "owned");

    StoppedCallerSync sync;
    std::atomic<bool> holder_entered{false};
    store->setRemovalAttemptHookForTest([&]
    {
        if (!holder_entered.exchange(true))
            sync.parkBlocker();
    });
    SCOPE_EXIT({ store->setRemovalAttemptHookForTest({}); });

    std::future<int> holder = std::async(std::launch::async, [&] { return exceptionCodeOf([&] { store->dropNamespace(ns); }); });
    ASSERT_TRUE(sync.waitBlockerParked());

    int follower_code = 0;
    bool returned_while_holder_parked = false;
    CasRefLedger::RemovalFlagsForTest flags_on_return;
    std::thread follower([&]
    {
        std::optional<DB::ThreadStatus> thread_status;
        thread_status.emplace();
        DB::Cas::tests::CasKillableQuery query(getContext().context);
        auto background_stopped = std::make_shared<std::atomic<bool>>(false);
        const auto background = DB::Cas::tests::backgroundOwnerStoppedBy(background_stopped);
        const auto stop = DB::Cas::tests::stopperOf(owner, query, background_stopped);
        /// The holder passed this hook before it parked, so only the follower stops here. A killed query
        /// keeps waiting, so the holder is released from here; the follower has not claimed the attempt yet.
        store->setRemovalRuntimeAcquiredHookForTest([&]
        {
            stop();
            if (owner == StoppedBy::Query)
                sync.stoppedCallerReturned();
        });
        follower_code = exceptionCodeOf([&] { store->dropNamespace(ns); });
        store->setRemovalRuntimeAcquiredHookForTest(nullptr);
        flags_on_return = store->removalFlagsForTest(ns);
        returned_while_holder_parked = sync.stoppedCallerReturned();
    });
    follower.join();
    ASSERT_EQ(holder.wait_for(STOP_WATCHDOG), std::future_status::ready);

    if (owner == StoppedBy::Background)
    {
        EXPECT_EQ(follower_code, DB::ErrorCodes::ABORTED);
        EXPECT_TRUE(returned_while_holder_parked) << "the stopped follower waited for the holder's attempt";
        EXPECT_TRUE(flags_on_return.attempt_active) << "the holder's attempt must stay claimed";
        EXPECT_TRUE(flags_on_return.admission_closed) << "the holder's closed lane must stay closed";
    }
    else
    {
        EXPECT_EQ(follower_code, 0) << "a killed query's removal completes after the holder's";
        EXPECT_FALSE(returned_while_holder_parked);
        EXPECT_FALSE(flags_on_return.attempt_active);
    }
    EXPECT_EQ(holder.get(), 0);
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

}

/// A removal whose background owner stops leaves; the attempt stays claimed by the removal that holds it, which then
/// completes.
TEST(CASRefWriterNamespaceRemoval, BackgroundStoppedRemovalFollowerLeavesOwnerClaimed)
{
    runRemovalFollowerStoppedWhileWaiting(StoppedBy::Background);
}

/// A removal whose query is killed keeps waiting and completes after the holder.
TEST(CASRefWriterNamespaceRemoval, KilledRemovalFollowerCompletesAfterTheHolder)
{
    runRemovalFollowerStoppedWhileWaiting(StoppedBy::Query);
}

/// A namespace removal run by a killed query on a healthy store completes: every request it needs is sent.
TEST(CASRefWriterNamespaceRemoval, KilledQuerysRemovalCompletesOnAHealthyStore)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    const RootNamespace ns{"srv1/killed_removal"};
    publishEmptyPart(store, ns, "owned");

    int code = -1;
    std::thread killed([&]
    {
        std::optional<DB::ThreadStatus> thread_status;
        thread_status.emplace();
        DB::Cas::tests::CasKillableQuery query(getContext().context);
        query.kill();
        code = exceptionCodeOf([&] { store->dropNamespace(ns); });
    });
    killed.join();

    EXPECT_EQ(code, 0);
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

namespace
{

/// A removal's owner stops while it waits for appends admitted before its closure, with the catalog row left
/// `Live` or turned `Removing` meanwhile.
void runRemovalStoppedDuringPositiveDrain(StoppedBy owner)
{
    for (const bool row_turns_removing : {false, true})
    {
        SCOPED_TRACE(row_turns_removing ? "row turned Removing" : "exact Live");
        auto backend = std::make_shared<RefWriterTestBackend>();
        auto store = openPool(backend, wedgeTestBudget());
        auto clock = VirtualRetryClock::installOn(store);
        const RootNamespace ns{row_turns_removing ? "srv1/stopped_drain_removing" : "srv1/stopped_drain_live"};
        publishEmptyPart(store, ns, "owned");
        const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, store->layout(), ns);

        StoppedCallerSync sync;
        std::atomic<bool> leader_entered{false};
        store->setRefPreCarveHookForTest([&]
        {
            if (!leader_entered.exchange(true))
                sync.parkBlocker();
        });
        SCOPE_EXIT({ store->setRefPreCarveHookForTest(nullptr); });

        std::future<int> leader = std::async(std::launch::async, [&] { return exceptionCodeOf([&] { updatePublishedAt(store, ns); }); });
        ASSERT_TRUE(sync.waitBlockerParked());

        int removal_code = 0;
        bool returned_while_leader_parked = false;
        CasRefLedger::RemovalFlagsForTest flags_on_return;
        std::function<void()> stop_removal;
        std::atomic<bool> removal_query_ready{false};
        std::thread removal([&]
        {
            std::optional<DB::ThreadStatus> thread_status;
            thread_status.emplace();
            DB::Cas::tests::CasKillableQuery query(getContext().context);
            auto background_stopped = std::make_shared<std::atomic<bool>>(false);
            const auto background = DB::Cas::tests::backgroundOwnerStoppedBy(background_stopped);
            stop_removal = DB::Cas::tests::stopperOf(owner, query, background_stopped);
            removal_query_ready = true;
            removal_code = exceptionCodeOf([&] { store->dropNamespace(ns); });
            flags_on_return = store->removalFlagsForTest(ns);
            returned_while_leader_parked = sync.stoppedCallerReturned();
        });
        /// Only the drain wait follows the closure, so a closed lane means the removal is in, or entering, that wait.
        const bool closed = spinUntil([&] { return store->removalFlagsForTest(ns).admission_closed; });
        EXPECT_TRUE(closed);
        if (row_turns_removing)
            rewriteCatalogRow(backend, store->layout(), ns, CatalogEntry{
                .ns = ns, .state = NsState::Removing, .incarnation = life.incarnation, .removal_started_round = 0});
        ASSERT_TRUE(removal_query_ready.load());
        stop_removal();
        /// A killed query keeps waiting, so the parked leader is released independently.
        if (owner == StoppedBy::Query)
            sync.stoppedCallerReturned();
        removal.join();
        ASSERT_EQ(leader.wait_for(STOP_WATCHDOG), std::future_status::ready);

        EXPECT_EQ(leader.get(), 0) << "the append admitted before the closure commits";
        if (owner == StoppedBy::Query)
        {
            EXPECT_EQ(removal_code, 0) << "a killed query's removal completes once the admitted append committed";
            EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
            continue;
        }
        EXPECT_EQ(removal_code, DB::ErrorCodes::ABORTED);
        EXPECT_TRUE(returned_while_leader_parked) << "the stopped removal waited for the admitted append";
        EXPECT_FALSE(flags_on_return.attempt_active);
        EXPECT_EQ(flags_on_return.admission_closed, row_turns_removing);
        if (row_turns_removing)
        {
            expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { updatePublishedAt(store, ns); });
        }
        else
        {
            EXPECT_EQ(catalogEntryOrThrow(backend, store->layout(), ns).state, NsState::Live);
            EXPECT_NO_THROW(updatePublishedAt(store, ns)) << "the proven Live lane must be open again";
        }
    }
}

}

/// A removal whose background owner stops while it waits for appends admitted before its closure sent nothing.
/// It reopens the lane only when a fresh read proves the exact `Live` row; a row turned `Removing` meanwhile keeps
/// it closed. The admitted append commits either way.
TEST(CASRefWriterNamespaceRemoval, BackgroundStoppedPositiveDrainReopensOnlyItsProvenLiveLane)
{
    runRemovalStoppedDuringPositiveDrain(StoppedBy::Background);
}

/// A removal whose query is killed while it waits for an admitted append keeps waiting and removes the namespace
/// once the append has committed.
TEST(CASRefWriterNamespaceRemoval, KilledQuerysRemovalWaitsForTheAdmittedAppendAndCompletes)
{
    runRemovalStoppedDuringPositiveDrain(StoppedBy::Query);
}

/// The `Live -> Removing` reply is lost and the owner stops while the write's settling read is in flight. The
/// read is owed and cannot prove the outcome, so the write is not resent, the caller gets the unresolved
/// retry-later exit, and the lane stays closed against the write that may still land.
TEST(CASRefWriterNamespaceRemoval, StopDuringRemovingSettlementKeepsUnresolvedExit)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/stop_during_removing_settlement"};
    publishEmptyPart(store, ns, "owned");
    const String catalog_key = store->layout().refCatalogKey();
    const size_t catalog_writes_before = catalogWritesInJournal(backend, store->layout());

    StoppedCallerSync sync;
    std::atomic<bool> parked_once{false};
    backend->read_observer = [&](const String & key)
    {
        if (key == catalog_key && backend->catalog_cas_fault_fired && !parked_once.exchange(true))
            sync.parkBlocker();
    };
    SCOPE_EXIT({ backend->read_observer = {}; });
    backend->catalog_fault_key = catalog_key;
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::ThrowUncommitted;

    int removal_code = 0;
    std::function<void()> kill_removal;
    std::thread removal([&]
    {
        std::optional<DB::ThreadStatus> thread_status;
        thread_status.emplace();
        DB::Cas::tests::CasKillableQuery query(getContext().context);
        kill_removal = [&query] { query.kill(); };
        removal_code = exceptionCodeOf([&] { store->dropNamespace(ns); });
        sync.stoppedCallerReturned();
    });
    const bool parked = sync.waitBlockerParked();
    EXPECT_TRUE(parked) << "the lost write was never settled by a read";
    if (parked)
        kill_removal();
    {
        std::lock_guard lock(sync.mutex);
        sync.stopped_returned = true;
    }
    sync.cv.notify_all();
    removal.join();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::None;

    EXPECT_EQ(removal_code, DB::ErrorCodes::NETWORK_ERROR);
    EXPECT_EQ(catalogWritesInJournal(backend, store->layout()) - catalog_writes_before, 1u) << "a stopped owner resends nothing";
    EXPECT_EQ(catalogEntryOrThrow(backend, store->layout(), ns).state, NsState::Live);
    expectPositiveLaneClosed(store, ns);
}

/// A refusal at the admission check inside `beginRemoving` comes before any write is sent, so nothing can
/// land and a fresh `Live` row reopens the lane. The boot clock reads past the lease deadline exactly once,
/// at that check.
TEST(CASRefWriterNamespaceRemoval, RefusedBeginRemovingBeforeAnySendReopensTheLane)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    constexpr uint64_t boot_ms = 1'000;
    auto lease_gone_once = std::make_shared<std::atomic<bool>>(false);
    PoolConfig config;
    config.cas_request_budget = wedgeTestBudget();
    config.boot_ms_fn = [lease_gone_once]
    {
        return lease_gone_once->exchange(false) ? boot_ms + 1'000'000'000 : boot_ms;
    };
    auto store = openPoolWithConfig(backend, std::move(config));
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/refused_begin_removing"};
    publishEmptyPart(store, ns, "owned");

    bool gc_state_read = false;
    bool armed = false;
    backend->read_observer = [&](const String & key)
    {
        if (key == layout.gcStateKey())
            gc_state_read = true;
        else if (key == layout.refCatalogKey() && gc_state_read && !armed)
        {
            armed = true;
            lease_gone_once->store(true);
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    backend->clearRequestJournal();
    EXPECT_THROW(store->dropNamespace(ns), DB::Exception);
    ASSERT_TRUE(armed) << "the removal never reached the catalog read of `beginRemoving`";
    EXPECT_FALSE(lease_gone_once->load()) << "the lease was never reported gone at the admission check";
    EXPECT_EQ(catalogWritesInJournal(backend, layout), 0u) << "the refused drop must not have sent a catalog write";
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);

    EXPECT_NO_THROW(updatePublishedAt(store, ns));
    EXPECT_NO_THROW(store->dropNamespace(ns));
}

/// A conflict found before the first write is sent leaves nothing that can land, so the row returning to
/// the value this call observed reopens the lane.
TEST(CASRefWriterNamespaceRemoval, EntryChangedBeforeAnySendReopensTheLane)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/entry_changed_begin_removing"};
    publishEmptyPart(store, ns, "owned");

    const RefCatalog original = readCatalogForTest(backend, layout).catalog;
    ASSERT_EQ(original.entries.size(), 1U);
    RefCatalog other_life = original;
    other_life.entries.front().incarnation = UInt128{0xfeed};
    const auto set_catalog = [&](const RefCatalog & catalog)
    {
        DB::Cas::tests::OperationForTest op(*backend);
        const auto got = (*op).read(layout.refCatalogKey(), Retry::once());
        ASSERT_TRUE(got.has_value());
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(layout.refCatalogKey(), encodeRefCatalog(catalog), got->etag, Retry::once())));
    };

    bool swapped = false;
    bool restored = false;
    bool in_observer = false;
    int catalog_reads_since_swap = 0;
    backend->read_observer = [&](const String & key)
    {
        if (in_observer)
            return;
        in_observer = true;
        SCOPE_EXIT({ in_observer = false; });
        if (key == layout.gcStateKey() && !swapped)
        {
            swapped = true;
            set_catalog(other_life);
        }
        else if (key == layout.refCatalogKey() && swapped && !restored && ++catalog_reads_since_swap == 3)
        {
            restored = true;
            set_catalog(original);
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    backend->clearRequestJournal();
    EXPECT_THROW(store->dropNamespace(ns), DB::Exception);
    ASSERT_TRUE(restored) << "the schedule never reached the catch-side catalog read";
    EXPECT_EQ(readCatalogForTest(backend, layout).catalog, original);
    EXPECT_EQ(catalogWritesInJournal(backend, layout), 2u) << "only the test's own two swaps may write the catalog";

    EXPECT_NO_THROW(updatePublishedAt(store, ns));
    EXPECT_NO_THROW(store->dropNamespace(ns));
}

/// Nothing was sent when the read before `beginRemoving` fails, so an unchanged `Live` row reopens the lane.
TEST(CASRefWriterNamespaceRemoval, FailureBeforeBeginRemovingReopensTheLane)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/failure_before_begin_removing"};
    publishEmptyPart(store, ns, "owned");

    backend->get_fault_key = layout.gcStateKey();
    backend->get_fault_count = 1;
    EXPECT_THROW(store->dropNamespace(ns), std::exception);
    EXPECT_EQ(backend->get_fault_count, 0) << "the gc/state read was never reached";
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);

    EXPECT_NO_THROW(updatePublishedAt(store, ns));
}

/// A failed catalog read inside `beginRemoving` comes before its first write, so an unchanged `Live` row
/// reopens the lane. The first two catalog reads are the initial discovery and the post-close observation.
TEST(CASRefWriterNamespaceRemoval, ReadFailureInsideBeginRemovingReopensTheLane)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/read_failure_inside_begin_removing"};
    publishEmptyPart(store, ns, "owned");

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_gets_before_fault = 2;
    backend->catalog_get_fault_count = 1;
    backend->clearRequestJournal();
    EXPECT_THROW(store->dropNamespace(ns), std::exception);
    EXPECT_EQ(backend->catalog_get_fault_count, 0) << "the catalog read of `beginRemoving` was never reached";
    EXPECT_EQ(catalogWritesInJournal(backend, layout), 0u) << "the failed drop must not have sent a catalog write";
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);

    EXPECT_NO_THROW(updatePublishedAt(store, ns));
    EXPECT_NO_THROW(store->dropNamespace(ns));
}

/// An attempt was sent and not answered; the lease then runs out before the next request. The
/// unanswered attempt can still land, so the lane stays closed. This lease lever trips the engine's own
/// gate first, so the outcome is a lease give-up, not `FencedOut`;
/// `FencedOutAfterASentAttemptKeepsTheLaneClosed` covers that outcome.
TEST(CASRefWriterNamespaceRemoval, LeaseGoneAfterASentAttemptKeepsTheLaneClosed)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    constexpr uint64_t boot_ms = 1'000;
    auto lease_gone_once = std::make_shared<std::atomic<bool>>(false);
    PoolConfig config;
    config.cas_request_budget = wedgeTestBudget();
    config.boot_ms_fn = [lease_gone_once]
    {
        return lease_gone_once->exchange(false) ? boot_ms + 1'000'000'000 : boot_ms;
    };
    auto store = openPoolWithConfig(backend, std::move(config));
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/lease_gone_after_sent_attempt"};
    publishEmptyPart(store, ns, "owned");

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::HoldUncommitted;
    bool armed = false;
    backend->read_observer = [&](const String & key)
    {
        if (key == layout.refCatalogKey() && backend->catalog_cas_fault_fired && !armed)
        {
            armed = true;
            lease_gone_once->store(true);
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    expectThrowsCodeWithMessage(
        DB::ErrorCodes::NETWORK_ERROR, "gave up at the lease deadline", [&] { store->dropNamespace(ns); });
    ASSERT_TRUE(armed) << "the removal never read the catalog after the unanswered attempt";
    EXPECT_FALSE(lease_gone_once->load()) << "the lease was never reported gone";
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);
    expectPositiveLaneClosed(store, ns);
}

/// An attempt was sent and not answered; the drop's own admission check then fails, with the lease back
/// before the catch-side read. The unanswered attempt can still land, so the lane stays closed. The check
/// that trips is the first lease read after the second catalog read, which is the one inside the update's
/// `decide` step; the first catalog read after the attempt is the engine's resolve read.
TEST(CASRefWriterNamespaceRemoval, FencedOutAfterASentAttemptKeepsTheLaneClosed)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    constexpr uint64_t boot_ms = 1'000;
    constexpr int admission_catalog_read = 2;
    auto lease_gone_once = std::make_shared<std::atomic<bool>>(false);
    PoolConfig config;
    config.cas_request_budget = wedgeTestBudget();
    config.boot_ms_fn = [lease_gone_once]
    {
        return lease_gone_once->exchange(false) ? boot_ms + 1'000'000'000 : boot_ms;
    };
    auto store = openPoolWithConfig(backend, std::move(config));
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/fenced_out_after_sent_attempt"};
    publishEmptyPart(store, ns, "owned");

    const RefCatalog original = readCatalogForTest(backend, layout).catalog;
    ASSERT_EQ(original.entries.size(), 1U);
    RefCatalog other_life = original;
    other_life.entries.front().incarnation = UInt128{0xfeed};
    const auto set_catalog = [&](const RefCatalog & catalog)
    {
        DB::Cas::tests::OperationForTest op(*backend);
        const auto got = (*op).read(layout.refCatalogKey(), Retry::once());
        ASSERT_TRUE(got.has_value());
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(layout.refCatalogKey(), encodeRefCatalog(catalog), got->etag, Retry::once())));
    };

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::HoldUncommitted;
    bool swapped = false;
    bool restored = false;
    bool in_observer = false;
    int catalog_reads_since_fault = 0;
    backend->read_observer = [&](const String & key)
    {
        if (in_observer || key != layout.refCatalogKey() || !backend->catalog_cas_fault_fired)
            return;
        in_observer = true;
        SCOPE_EXIT({ in_observer = false; });
        ++catalog_reads_since_fault;
        if (catalog_reads_since_fault == admission_catalog_read)
            lease_gone_once->store(true);
        /// The kept write stays kept; only the injected fault is switched off so the test's own writes land.
        if (catalog_reads_since_fault == 1)
        {
            swapped = true;
            backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::None;
            set_catalog(other_life);
        }
        else if (catalog_reads_since_fault == 3)
        {
            restored = true;
            set_catalog(original);
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    expectThrowsCodeWithMessage(
        DB::ErrorCodes::NETWORK_ERROR, "the mount fence moved while beginning removal",
        [&] { store->dropNamespace(ns); });
    ASSERT_TRUE(backend->catalog_cas_fault_fired) << "no removal attempt was sent and held";
    ASSERT_TRUE(swapped && restored) << "the schedule never reached the catch-side catalog read";
    EXPECT_FALSE(lease_gone_once->load()) << "the lease was never reported gone";
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);
    expectPositiveLaneClosed(store, ns);
}

/// An attempt was sent and not answered; the row then differs from the one this call observed
/// (`EntryChanged`) and returns to it before the catch-side read. The unanswered attempt can still land,
/// so the lane stays closed.
TEST(CASRefWriterNamespaceRemoval, EntryChangedAfterASentAttemptKeepsTheLaneClosed)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/entry_changed_after_sent_attempt"};
    publishEmptyPart(store, ns, "owned");

    const RefCatalog original = readCatalogForTest(backend, layout).catalog;
    ASSERT_EQ(original.entries.size(), 1U);
    RefCatalog other_life = original;
    other_life.entries.front().incarnation = UInt128{0xfeed};
    const auto set_catalog = [&](const RefCatalog & catalog)
    {
        DB::Cas::tests::OperationForTest op(*backend);
        const auto got = (*op).read(layout.refCatalogKey(), Retry::once());
        ASSERT_TRUE(got.has_value());
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(layout.refCatalogKey(), encodeRefCatalog(catalog), got->etag, Retry::once())));
    };

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::HoldUncommitted;
    bool swapped = false;
    bool restored = false;
    bool in_observer = false;
    int catalog_reads_since_fault = 0;
    backend->read_observer = [&](const String & key)
    {
        if (in_observer || key != layout.refCatalogKey() || !backend->catalog_cas_fault_fired)
            return;
        in_observer = true;
        SCOPE_EXIT({ in_observer = false; });
        ++catalog_reads_since_fault;
        /// The kept write stays kept; only the injected fault is switched off so the test's own writes land.
        if (catalog_reads_since_fault == 1)
        {
            swapped = true;
            backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::None;
            set_catalog(other_life);
        }
        else if (catalog_reads_since_fault == 3)
        {
            restored = true;
            set_catalog(original);
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    expectThrowsCodeWithMessage(
        DB::ErrorCodes::NETWORK_ERROR, "its exact catalog row changed while beginning removal",
        [&] { store->dropNamespace(ns); });
    ASSERT_TRUE(swapped && restored) << "the schedule never reached the catch-side catalog read";
    EXPECT_EQ(readCatalogForTest(backend, layout).catalog, original);
    expectPositiveLaneClosed(store, ns);
}

/// A slow first catalog read carries the clock past a whole window; the creator-fence read after it is
/// sent and ends at its own window.
TEST(CASRefWriterNamespaceRemoval, DropSendsItsCreatorFenceReadAfterASlowFirstRead)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/slow_creator_fence_read"};
    const String foreign_creator = "foreign-creator";

    CatalogEntry creating;
    creating.ns = ns;
    creating.state = NsState::Creating;
    creating.incarnation = UInt128{0xc001};
    creating.creator = CreatorFence{.server_root_id = foreign_creator, .writer_epoch = 7, .fence_generation = 1};
    casAdmitEntryForTest(backend, layout, 1, creating);

    std::optional<uint64_t> first_read_ended_ms;
    size_t fence_reads = 0;
    backend->read_observer = [&](const String & key)
    {
        if (key == layout.refCatalogKey() && !first_read_ended_ms)
        {
            clock->advance(kDefaultRequestWindowMs + 10'000);
            first_read_ended_ms = clock->nowMs();
        }
        if (key == layout.mountKey(foreign_creator))
        {
            ++fence_reads;
            throw DB::Exception(DB::ErrorCodes::S3_ERROR, "simulated transient GET failure");
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    EXPECT_THROW(store->dropNamespace(ns), DB::Exception);
    ASSERT_TRUE(first_read_ended_ms.has_value());
    EXPECT_GT(fence_reads, 0U) << "the creator fence was never read";
    EXPECT_LE(clock->nowMs() - *first_read_ended_ms, kOneWindowPlusBackoffMs)
        << "the creator-fence read outlived its own window";
}

namespace
{

/// A foreign `Creating` row under `foreign-creator` at writer epoch 7, seeded into a fresh pool.
void seedForeignCreating(const std::shared_ptr<RefWriterTestBackend> & backend, const Layout & layout, const RootNamespace & ns)
{
    CatalogEntry creating;
    creating.ns = ns;
    creating.state = NsState::Creating;
    creating.incarnation = UInt128{0xc001};
    creating.creator = CreatorFence{.server_root_id = "foreign-creator", .writer_epoch = 7, .fence_generation = 1};
    casAdmitEntryForTest(backend, layout, 1, creating);
}

/// Runs `refuse` once, which must throw `NETWORK_ERROR` after exactly one read of the creator's mount
/// slot, leaving the row `Creating`. Returns the message.
String refusalMessageWithOneSlotRead(
    const std::shared_ptr<RefWriterTestBackend> & backend, const Layout & layout, const std::function<void()> & refuse)
{
    const auto reads_before = backend->getCount(layout.mountKey("foreign-creator"));
    const String message = DB::Cas::tests::messageOf(DB::ErrorCodes::NETWORK_ERROR, refuse);
    EXPECT_EQ(backend->getCount(layout.mountKey("foreign-creator")) - reads_before, 1u);
    const auto catalog = readCatalogForTest(backend, layout).catalog;
    EXPECT_EQ(catalog.entries.size(), 1u);
    if (!catalog.entries.empty())
        EXPECT_EQ(catalog.entries.front().state, NsState::Creating);
    return message;
}

}

/// The refusal names the creator's fence and what its mount slot holds, so a regressed slot can be
/// told from a live creator.
TEST(CASRefWriterNamespaceRemoval, DropReportsCreatorFenceAndMountSlot)
{
    const RootNamespace ns{"srv1/creator_fence_message"};
    {
        auto backend = std::make_shared<RefWriterTestBackend>();
        auto store = openPool(backend, wedgeTestBudget());
        const Layout & layout = store->layout();
        seedForeignCreating(backend, layout, ns);
        ASSERT_EQ(claimMount(*DB::Cas::tests::OperationForTest(backend), layout, "foreign-creator", UInt128(1), 3, 1000, 500).kind,
                  MountClaimResult::Claimed);
        const String message = refusalMessageWithOneSlotRead(backend, layout, [&] { store->dropNamespace(ns); });
        EXPECT_NE(message.find("root 'foreign-creator', writer epoch 7"), String::npos) << message;
        EXPECT_NE(message.find("mount slot is at writer epoch 3"), String::npos) << message;
    }
    {
        auto backend = std::make_shared<RefWriterTestBackend>();
        auto store = openPool(backend, wedgeTestBudget());
        const Layout & layout = store->layout();
        seedForeignCreating(backend, layout, ns);
        const String message = refusalMessageWithOneSlotRead(backend, layout, [&] { store->dropNamespace(ns); });
        EXPECT_NE(message.find("mount slot is absent"), String::npos) << message;
        ASSERT_TRUE(createRaw(backend, layout.mountKey("foreign-creator"), "garbage-not-a-lease"));
        const String garbled = refusalMessageWithOneSlotRead(backend, layout, [&] { store->dropNamespace(ns); });
        EXPECT_NE(garbled.find("mount slot does not decode"), String::npos) << garbled;
    }
}

TEST(CASRefWriterNamespaceRemoval, RecoveryReportsCreatorFenceAndMountSlot)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/creator_fence_recovery_message"};
    seedForeignCreating(backend, layout, ns);
    ASSERT_EQ(claimMount(*DB::Cas::tests::OperationForTest(backend), layout, "foreign-creator", UInt128(1), 3, 1000, 500).kind,
              MountClaimResult::Claimed);
    const String message = refusalMessageWithOneSlotRead(backend, layout, [&] { (void)store->namespaceLife(ns); });
    EXPECT_NE(message.find("root 'foreign-creator', writer epoch 7"), String::npos) << message;
    EXPECT_NE(message.find("mount slot is at writer epoch 3"), String::npos) << message;
}

/// A slow first catalog read carries the clock past a whole window; the `gc/state` read of the removal
/// decision is sent and ends at its own window.
TEST(CASRefWriterNamespaceRemoval, DropSendsItsGcStateReadAfterASlowFirstRead)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/gc_state_read_after_slow_read"};
    publishEmptyPart(store, ns, "owned");

    std::optional<uint64_t> first_read_ended_ms;
    size_t gc_state_reads = 0;
    backend->read_observer = [&](const String & key)
    {
        if (key == layout.refCatalogKey() && !first_read_ended_ms)
        {
            clock->advance(kDefaultRequestWindowMs + 10'000);
            first_read_ended_ms = clock->nowMs();
        }
        if (key == layout.gcStateKey())
        {
            ++gc_state_reads;
            throw DB::Exception(DB::ErrorCodes::S3_ERROR, "simulated transient GET failure");
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    EXPECT_THROW(store->dropNamespace(ns), DB::Exception);
    ASSERT_TRUE(first_read_ended_ms.has_value());
    EXPECT_GT(gc_state_reads, 0U) << "the gc/state read was never sent";
    EXPECT_LE(clock->nowMs() - *first_read_ended_ms, kOneWindowPlusBackoffMs)
        << "the gc/state read outlived its own window";
}

/// A slow first catalog read carries the clock past a whole window; the `Live -> Removing` catalog
/// update is sent and ends at its own window.
TEST(CASRefWriterNamespaceRemoval, DropSendsItsCatalogUpdateAfterASlowFirstRead)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/catalog_update_after_slow_read"};
    publishEmptyPart(store, ns, "owned");

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::ThrowUncommitted;
    std::optional<uint64_t> first_read_ended_ms;
    backend->read_observer = [&](const String & key)
    {
        if (key == layout.refCatalogKey() && !first_read_ended_ms)
        {
            clock->advance(kDefaultRequestWindowMs + 10'000);
            first_read_ended_ms = clock->nowMs();
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    EXPECT_THROW(store->dropNamespace(ns), DB::Exception);
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::None;
    ASSERT_TRUE(first_read_ended_ms.has_value());
    EXPECT_TRUE(backend->catalog_cas_fault_fired) << "no catalog write was sent";
    EXPECT_LE(clock->nowMs() - *first_read_ended_ms, kOneWindowPlusBackoffMs)
        << "the catalog update outlived its own window";
}

/// A gap longer than the window between two requests of the removal does not end it: the reads after
/// the gap are sent.
/// The `gc/state` read then fails before any write is sent, the catch-side read finds the row `Live`, and
/// the lane reopens.
TEST(CASRefWriterNamespaceRemoval, AReadFailingAfterAGapLongerThanTheWindowLeavesTheLaneOpen)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/gap_longer_than_window"};
    publishEmptyPart(store, ns, "owned");

    std::optional<uint64_t> gap_ended_ms;
    store->setRemovalAttemptHookForTest([&]
    {
        clock->advance(kDefaultRequestWindowMs + 10'000);
        gap_ended_ms = clock->nowMs();
    });
    SCOPE_EXIT({ store->setRemovalAttemptHookForTest({}); });
    size_t gc_state_reads = 0;
    backend->read_observer = [&](const String & key)
    {
        if (key == layout.gcStateKey() && gap_ended_ms)
        {
            ++gc_state_reads;
            throw DB::Exception(DB::ErrorCodes::S3_ERROR, "simulated transient GET failure");
        }
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });
    const size_t catalog_writes_before = catalogWritesInJournal(backend, layout);

    expectThrowsCodeWithMessage(
        DB::ErrorCodes::NETWORK_ERROR, "gave up at the policy deadline", [&] { store->dropNamespace(ns); });
    ASSERT_TRUE(gap_ended_ms.has_value());
    EXPECT_GT(gc_state_reads, 0U) << "the removal's reads after the gap were never sent";
    EXPECT_LE(clock->nowMs() - *gap_ended_ms, kOneWindowPlusBackoffMs)
        << "the gc/state read outlived its own window";
    EXPECT_EQ(catalogWritesInJournal(backend, layout), catalog_writes_before) << "a catalog write was sent";
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);
    EXPECT_NO_THROW(updatePublishedAt(store, ns));
}

/// Another server lands an unrelated catalog row inside every `Live -> Removing` write, so each write is
/// refused and the update ends at its submission cap. A write was sent, so the lane stays closed even
/// though the row still reads `Live`. An insert is refused before it sends anything, so it leaves no cleanup
/// duty and does not pin the build floor, and a retried removal completes.
TEST(CASRefWriterNamespaceRemoval, ACapExitAfterSendsLeavesTheLaneClosedAndARetriedDropCompletes)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    /// Pauses take no time, so the submission cap and not a window ends the update.
    store->setCasRetrySleepForTest([](uint64_t) {});
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/cap_exit_after_sends"};
    publishEmptyPart(store, ns, "owned");

    backend->catalog_fault_key = layout.refCatalogKey();
    bool racing = false;
    bool in_observer = false;
    size_t rival_rows = 0;
    store->setRemovalAttemptHookForTest([&] { racing = true; });
    SCOPE_EXIT({ store->setRemovalAttemptHookForTest({}); });
    backend->read_observer = [&](const String & key)
    {
        if (!racing || in_observer || key != layout.refCatalogKey())
            return;
        in_observer = true;
        SCOPE_EXIT({ in_observer = false; });
        /// Zero-padded, so each appended row sorts after the ones before it.
        RefCatalog rival = readCatalogForTest(backend, layout).catalog;
        rival.entries.push_back(CatalogEntry{
            .ns = RootNamespace{fmt::format("srv2/rival_{:03}", rival_rows)}, .state = NsState::Live,
            .incarnation = UInt128(0xa000 + rival_rows)});
        ++rival_rows;
        backend->catalog_replacement_bytes = encodeRefCatalog(rival);
        backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::OtherWriterReplacement;
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });
    const size_t catalog_writes_before = catalogWritesInJournal(backend, layout);

    expectThrowsCodeWithMessage(
        DB::ErrorCodes::NETWORK_ERROR, "did not converge after 100 submissions", [&] { store->dropNamespace(ns); });
    store->setRemovalAttemptHookForTest({});
    racing = false;
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::None;
    EXPECT_EQ(catalogWritesInJournal(backend, layout) - catalog_writes_before, 100U);
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);
    expectPositiveLaneClosed(store, ns);

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "retry the `DROP TABLE`",
        [&] { (void)publishEmptyPart(store, ns, "inserted_after_the_failed_drop"); });
    EXPECT_FALSE(store->writerCleanupDutiesPendingForTest()) << "the refused insert left a cleanup duty";
    EXPECT_EQ(store->minActive(), store->peekNextBuildSeq()) << "the refused insert pins the build floor";

    EXPECT_NO_THROW(store->dropNamespace(ns)) << "a retried removal completes";
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// A transaction whose precommit landed calls `precommitAdd` again after the lane closed. The refusal of
/// that second call must keep the first call's duty, so `abandon` neither forgets the binding nor deletes
/// the manifest body it names.
TEST(CASRefWriterNamespaceRemoval, ARefusedSecondPrecommitKeepsTheDurableDuty)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    store->setCasRetrySleepForTest([](uint64_t) {});
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/refused_second_precommit"};
    publishEmptyPart(store, ns, "owned");

    auto build = startBuildFor(store, ns, "held");
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, "held", id);
    ASSERT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Durable);

    backend->catalog_fault_key = layout.refCatalogKey();
    bool racing = false;
    bool in_observer = false;
    size_t rival_rows = 0;
    store->setRemovalAttemptHookForTest([&] { racing = true; });
    SCOPE_EXIT({ store->setRemovalAttemptHookForTest({}); });
    backend->read_observer = [&](const String & key)
    {
        if (!racing || in_observer || key != layout.refCatalogKey())
            return;
        in_observer = true;
        SCOPE_EXIT({ in_observer = false; });
        RefCatalog rival = readCatalogForTest(backend, layout).catalog;
        rival.entries.push_back(CatalogEntry{
            .ns = RootNamespace{fmt::format("srv2/rival_{:03}", rival_rows)}, .state = NsState::Live,
            .incarnation = UInt128(0xb000 + rival_rows)});
        ++rival_rows;
        backend->catalog_replacement_bytes = encodeRefCatalog(rival);
        backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::OtherWriterReplacement;
    };
    SCOPE_EXIT({ backend->read_observer = nullptr; });

    expectThrowsCodeWithMessage(
        DB::ErrorCodes::NETWORK_ERROR, "did not converge after 100 submissions", [&] { store->dropNamespace(ns); });
    store->setRemovalAttemptHookForTest({});
    racing = false;
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::None;
    expectPositiveLaneClosed(store, ns);

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "retry the `DROP TABLE`",
        [&] { build->precommitAdd(ns, "held", id); });
    EXPECT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Durable)
        << "the refused second call erased the first call's duty";

    bool abandoned = false;
    try
    {
        build->abandon();
        abandoned = true;
    }
    catch (const DB::Exception &) // NOLINT(bugprone-empty-catch)
    {
    }
    build.reset();
    const bool bound = independentFullReplayForTest(*backend, layout, ns).getPrecommits().contains({"held", id.ref});
    if (abandoned)
        EXPECT_FALSE(bound) << "abandon returned without removing the binding";
    else
        EXPECT_TRUE(store->writerCleanupDutiesPendingForTest()) << "a failed abandon left the binding without a cleanup duty";
    if (bound)
        EXPECT_TRUE(readOf(backend, layout.manifestKey(id))) << "the body a precommit binding names was deleted";
}

/// A remount replaces the runtime, and the new one starts with the lane open.
TEST(CASRefWriterNamespaceRemoval, RemountReopensTheLaneAfterAnAmbiguousBeginRemoving)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, wedgeTestBudget());
    auto clock = VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/ambiguous_then_remount"};
    publishEmptyPart(store, ns, "owned");

    dropWithAmbiguousCatalogWrite(backend, store, ns);
    expectPositiveLaneClosed(store, ns);

    fenceOutRefMount(*backend, store->layout().mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());
    EXPECT_NO_THROW(updatePublishedAt(store, ns));
}

/// A drop whose runtime is superseded by a remount after its drain must not write `Removing`: the runtime
/// of the new mount, which the drop never closed, already accepts writes.
TEST(CASRefWriterNamespaceRemoval, DropSupersededAfterItsDrainLeavesTheRowLive)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/drop_superseded_after_drain"};
    publishEmptyPart(store, ns, "owned");
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);

    DB::Cas::tests::ManualBarrier park;
    std::atomic<bool> parked_once{false};
    SCOPE_EXIT({ store->setRemovalAttemptHookForTest({}); });
    std::future<void> drop;
    SCOPE_EXIT({ park.release(); });

    store->setRemovalAttemptHookForTest([&]
    {
        if (!parked_once.exchange(true))
            park.arriveAndWait();
    });
    drop = std::async(std::launch::async, [&] { store->dropNamespace(ns); });
    park.waitUntilArrived();

    fenceOutRefMount(*backend, layout.mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());
    EXPECT_NO_THROW(updatePublishedAt(store, ns));

    park.release();
    ASSERT_EQ(drop.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "beginning removal", [&] { drop.get(); });
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Live);
    EXPECT_TRUE(store->resolveRef(ns, "owned"));

    EXPECT_NO_THROW(store->dropNamespace(ns));
    const CatalogEntry row = catalogEntryOrThrow(backend, layout, ns);
    EXPECT_EQ(row.state, NsState::Removing);
    EXPECT_EQ(row.incarnation, life.incarnation);
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// A promote passes its liveness checks, stalls across a self-remount, and appends after the stale-precommit
/// sweep of the new mount removed its precommit: the append is refused and commits nothing.
TEST(CASRefWriterRemount, PromoteStalledAcrossARemountAfterTheStaleSweepIsRefused)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/promote_stalled_across_remount"};
    publishEmptyPart(store, ns, "owned");
    auto build = startBuildFor(store, ns, "late");
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, "late", id);

    DB::Cas::tests::ManualBarrier park;
    std::atomic<bool> parked_once{false};
    SCOPE_EXIT({ build->setPromoteBeforeAppendHookForTest({}); });
    std::future<std::pair<int, String>> promote_result;
    SCOPE_EXIT({ park.release(); });

    build->setPromoteBeforeAppendHookForTest([&]
    {
        if (!parked_once.exchange(true))
            park.arriveAndWait();
    });
    promote_result = std::async(std::launch::async, [&]() -> std::pair<int, String>
    {
        try
        {
            build->promote(ns, "late", build->buildId(), id);
            return {0, "committed"};
        }
        catch (const DB::Exception & e)
        {
            return {e.code(), e.message()};
        }
    });
    park.waitUntilArrived();

    fenceOutRefMount(*backend, layout.mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());
    auto reclaims = std::make_shared<SharedEventLog>();
    store->setEventSink([reclaims](const CasEvent & e) { reclaims->push(e); });
    EXPECT_NO_THROW(updatePublishedAt(store, ns));
    store->setEventSink(nullptr);
    const auto reclaimed = reclaims->typed(CasLogEventType::PrecommitRemove);
    ASSERT_EQ(reclaimed.size(), 1u);
    EXPECT_EQ(reclaimed[0].reason, CasReasonCode::WriterSuperseded);
    const std::vector<RefTxnId> logs = listLogIdsForTest(*backend, layout, ns);

    park.release();
    ASSERT_EQ(promote_result.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const auto [code, message] = promote_result.get();
    EXPECT_EQ(code, DB::ErrorCodes::NETWORK_ERROR) << message;
    EXPECT_NE(message.find("is no longer the live owner"), String::npos) << message;
    EXPECT_EQ(listLogIdsForTest(*backend, layout, ns), logs);
    EXPECT_FALSE(store->resolveRef(ns, "late"));
}

namespace
{

/// Commits ref `owned`, turns the row `Removing` from outside and remounts, so the next caller builds a
/// fresh runtime for a `Removing` row. Returns the life.
NamespaceLifeId removingRowAfterRemount(
    const std::shared_ptr<RefWriterTestBackend> & backend, const PoolPtr & store, const RootNamespace & ns)
{
    const Layout & layout = store->layout();
    publishEmptyPart(store, ns, "owned");
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    setCatalogRowRemovingForTest(backend, layout, life);
    fenceOutRefMount(*backend, layout.mountKey("test"));
    if (!store->tryRemountOnce())
        throw std::runtime_error("test failed to remount");
    return life;
}

bool journalHasLogPut(const std::shared_ptr<RefWriterTestBackend> & backend, const String & log_prefix)
{
    const std::vector<String> journal = backend->requestJournal();
    const String log_put = "PUT " + log_prefix;
    return std::any_of(journal.begin(), journal.end(), [&](const String & entry) { return entry.starts_with(log_put); });
}

}

/// A presence probe builds the runtime for a `Removing` row; its lane must refuse writes and reads.
TEST(CASRefWriterNamespaceRemoval, RuntimeAdmittedForARemovingRowRefusesWrites)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removing_row_probe_runtime"};
    const NamespaceLifeId life = removingRowAfterRemount(backend, store, ns);
    ASSERT_FALSE(store->refTableCachedForTest(ns));
    const String log_prefix = layout.namespaceStreamPrefix(life) + "_log/";

    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns));
    EXPECT_FALSE(store->resolveRef(ns, "owned"));

    backend->clearRequestJournal();
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing in the catalog", [&] { updatePublishedAt(store, ns); });
    EXPECT_FALSE(journalHasLogPut(backend, log_prefix));
    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns));

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// A resumed `DROP` builds the runtime for a `Removing` row and parks in its recovery; a writer arriving
/// meanwhile is refused at once instead of waiting on the drop's recovery.
TEST(CASRefWriterNamespaceRemoval, ResumedDropOverARemovingRowAdmitsNoWriter)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const auto park = std::make_shared<ParkedRecovery>();
    park->armed = false;
    auto store = openPoolWithConfig(backend, ParkedRecovery::config(park));
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removing_row_resumed_drop"};
    const NamespaceLifeId life = removingRowAfterRemount(backend, store, ns);
    ASSERT_FALSE(store->refTableCachedForTest(ns));
    const String log_prefix = layout.namespaceStreamPrefix(life) + "_log/";
    park->armed = true;

    std::future<void> drop;
    std::future<String> writer;
    SCOPE_EXIT({ park->barrier.release(); });

    drop = std::async(std::launch::async, [&] { store->dropNamespace(ns); });
    park->barrier.waitUntilArrived();

    backend->clearRequestJournal();
    writer = std::async(std::launch::async, [&]() -> String
    {
        try
        {
            updatePublishedAt(store, ns);
            return "committed";
        }
        catch (const DB::Exception & e)
        {
            return e.message();
        }
    });
    ASSERT_EQ(writer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_NE(writer.get().find("is Removing in the catalog"), String::npos);
    EXPECT_FALSE(journalHasLogPut(backend, log_prefix));

    park->barrier.release();
    ASSERT_EQ(drop.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    EXPECT_NO_THROW(drop.get());
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// A failed drop reopens from a `Live` read taken before its lock; a probe that read `Removing` in between
/// must keep the lane closed.
TEST(CASRefWriterNamespaceRemoval, RemovingObservationWinsOverAnEarlierLiveReopenRead)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removing_wins_over_reopen"};
    publishEmptyPart(store, ns, "owned");
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    std::optional<bool> probe_answer;

    SCOPE_EXIT({ store->setRemovalReopenReadHookForTest({}); });
    store->setRemovalReopenReadHookForTest([&]
    {
        setCatalogRowRemovingForTest(backend, layout, life);
        probe_answer = store->namespaceStillLogicallyPresent(ns);
    });
    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_gets_before_fault = 1;   /// initial discovery succeeds; post-close observation fails
    backend->catalog_get_fault_count = 1;
    EXPECT_THROW(store->dropNamespace(ns), std::runtime_error);

    ASSERT_TRUE(probe_answer.has_value());
    EXPECT_TRUE(*probe_answer);
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing in the catalog", [&] { updatePublishedAt(store, ns); });

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// A drop that reads `Removing` closes the lane; the append queued before the close still commits, and the
/// terminal record comes after it. A positive append reads no catalog row, so the row does not refuse it.
TEST(CASRefWriterNamespaceRemoval, QueuedAppendDrainsBeforeTheTerminalOfADropThatObservedRemoving)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/queued_append_drains_before_terminal"};
    publishEmptyPart(store, ns, "owned");
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    auto build = startBuildFor(store, ns, "late");
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, "late", id);

    DB::Cas::tests::ManualBarrier append_park;
    DB::Cas::tests::ManualBarrier drop_park;
    std::atomic<bool> append_parked_once{false};
    std::atomic<bool> drop_parked_once{false};

    SCOPE_EXIT({
        store->setRefPreCarveHookForTest(nullptr);
        store->setRemovalRuntimeAcquiredHookForTest(nullptr);
    });
    std::future<String> promote_result;
    std::future<DropNamespaceStats> drop;
    std::future<String> refused;
    SCOPE_EXIT({
        append_park.release();
        drop_park.release();
    });

    store->setRefPreCarveHookForTest([&]
    {
        if (!append_parked_once.exchange(true))
            append_park.arriveAndWait();
    });
    promote_result = std::async(std::launch::async, [&]() -> String
    {
        try
        {
            build->promote(ns, "late", build->buildId(), id);
            return "committed";
        }
        catch (const DB::Exception & e)
        {
            return e.message();
        }
    });
    append_park.waitUntilArrived();

    setCatalogRowRemovingForTest(backend, layout, life);
    const std::vector<RefTxnId> logs = listLogIdsForTest(*backend, layout, ns);
    /// The drop stays parked right after its acquisition, so only that acquisition can have closed the lane
    /// the write below meets.
    store->setRemovalRuntimeAcquiredHookForTest([&]
    {
        if (!drop_parked_once.exchange(true))
            drop_park.arriveAndWait();
    });
    drop = std::async(std::launch::async, [&] { return store->dropNamespace(ns); });
    drop_park.waitUntilArrived();

    refused = std::async(std::launch::async, [&]() -> String
    {
        try
        {
            updatePublishedAt(store, ns);
            return "committed";
        }
        catch (const DB::Exception & e)
        {
            return e.message();
        }
    });
    ASSERT_EQ(refused.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the write queued behind the parked append instead of being refused";
    EXPECT_NE(refused.get().find("is Removing in the catalog"), String::npos);
    EXPECT_EQ(listLogIdsForTest(*backend, layout, ns), logs);

    drop_park.release();
    append_park.release();
    ASSERT_EQ(promote_result.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(promote_result.get(), "committed");
    ASSERT_EQ(drop.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    const DropNamespaceStats stats = drop.get();
    EXPECT_EQ(stats.committed_refs, 2u);
    EXPECT_EQ(stats.precommits, 0u);
    EXPECT_FALSE(store->resolveRef(ns, "late"));
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// A writer holding the runtime when its own pool's drop completes is refused by the closed lane alone.
TEST(CASRefWriterNamespaceRemoval, OwnDropRefusesAWriterThatHoldsTheRuntimeWithoutACatalogRead)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/own_drop_refuses_held_runtime"};
    publishEmptyPart(store, ns, "owned");
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    const String log_prefix = layout.namespaceStreamPrefix(life) + "_log/";

    DB::Cas::tests::ManualBarrier park;
    std::atomic<bool> parked_once{false};
    SCOPE_EXIT({ store->setAppendAfterRuntimeCaptureHookForTest(nullptr); });
    std::future<String> writer;
    SCOPE_EXIT({ park.release(); });

    store->setAppendAfterRuntimeCaptureHookForTest([&]
    {
        if (!parked_once.exchange(true))
            park.arriveAndWait();
    });
    writer = std::async(std::launch::async, [&]() -> String
    {
        try
        {
            updatePublishedAt(store, ns);
            return "committed";
        }
        catch (const DB::Exception & e)
        {
            return e.message();
        }
    });
    park.waitUntilArrived();

    EXPECT_NO_THROW(store->dropNamespace(ns));
    const uint64_t catalog_gets = backend->getCount(layout.refCatalogKey());
    backend->clearRequestJournal();

    park.release();
    ASSERT_EQ(writer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_NE(writer.get().find("is Removing: positive ref mutation admission is closed"), String::npos);
    EXPECT_EQ(backend->getCount(layout.refCatalogKey()), catalog_gets);
    EXPECT_FALSE(journalHasLogPut(backend, log_prefix));
}

/// An append validated before a remount is refused at its id allocation, by the detached runtime's flag alone.
TEST(CASRefWriterRemount, SupersededLeaderIsRefusedBeforeIdAllocationWithoutACatalogRead)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    CasRequestBudget budget;
    budget.attempt_timeout_ms = 100;
    budget.lease_safety_margin_ms = 100;
    auto fake_boot = std::make_shared<std::atomic<uint64_t>>(0);
    PoolConfig config;
    config.cas_request_budget = budget;
    config.boot_ms_fn = [fake_boot] { return fake_boot->load(); };
    config.wait_sleep_fn = [fake_boot](uint64_t ms) { *fake_boot += ms; };
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/remount_before_id_allocation"};
    publishEmptyPart(store, ns, "owned");
    const std::optional<NamespaceLifeId> cataloged = lifeIfCatalogedForTest(backend, layout, ns);
    ASSERT_TRUE(cataloged);
    const NamespaceLifeId life = *cataloged;
    const String log_prefix = layout.namespaceStreamPrefix(life) + "_log/";

    DB::Cas::tests::ManualBarrier park;
    std::atomic<bool> parked_once{false};
    SCOPE_EXIT({ store->setCarveHookForTest(nullptr); });
    std::future<String> writer;
    SCOPE_EXIT({ park.release(); });

    store->setCarveHookForTest([&](CasRefLedger::CarvePhaseForTest phase)
    {
        if (phase == CasRefLedger::CarvePhaseForTest::ValidateFinalOps && !parked_once.exchange(true))
            park.arriveAndWait();
    });
    writer = std::async(std::launch::async, [&]() -> String
    {
        try
        {
            updatePublishedAt(store, ns);
            return "committed";
        }
        catch (const DB::Exception & e)
        {
            return e.message();
        }
    });
    park.waitUntilArrived();

    fenceOutRefMount(*backend, layout.mountKey("test"));
    ASSERT_TRUE(store->tryRemountOnce());
    const uint64_t catalog_gets = backend->getCount(layout.refCatalogKey());
    backend->clearRequestJournal();

    park.release();
    ASSERT_EQ(writer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const String refusal = writer.get();
    EXPECT_NE(refusal.find("superseded by a self-remount before id allocation"), String::npos) << refusal;
    EXPECT_EQ(backend->getCount(layout.refCatalogKey()), catalog_gets);
    EXPECT_FALSE(journalHasLogPut(backend, log_prefix));

    EXPECT_NO_THROW(updatePublishedAt(store, ns)) << "the retry runs against the fresh runtime";
}

/// A GC round reads the catalog; a resident runtime whose exact row it reads as `Removing` is closed, so a
/// writer already holding that runtime is refused without a catalog read of its own.
TEST(CASRefWriterNamespaceRemoval, GcRoundClosesAResidentRuntimeWhoseRowIsRemoving)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/gc_closes_removing_runtime"};
    const RootNamespace live_ns{"srv1/gc_leaves_live_runtime_open"};
    publishEmptyPart(store, ns, "owned");
    publishEmptyPart(store, live_ns, "owned");
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    const String log_prefix = layout.namespaceStreamPrefix(life) + "_log/";

    DB::Cas::tests::ManualBarrier park;
    std::atomic<bool> parked_once{false};
    SCOPE_EXIT({ store->setAppendAfterRuntimeCaptureHookForTest(nullptr); });
    std::future<String> writer;
    SCOPE_EXIT({ park.release(); });

    store->setAppendAfterRuntimeCaptureHookForTest([&]
    {
        if (!parked_once.exchange(true))
            park.arriveAndWait();
    });
    writer = std::async(std::launch::async, [&]() -> String
    {
        try
        {
            updatePublishedAt(store, ns);
            return "committed";
        }
        catch (const DB::Exception & e)
        {
            return e.message();
        }
    });
    park.waitUntilArrived();

    setCatalogRowRemovingForTest(backend, layout, life);
    Gc gc(store, UInt128{1});
    EXPECT_TRUE(gc.runRegularRound().acquired_lease);

    const uint64_t catalog_gets = backend->getCount(layout.refCatalogKey());
    backend->clearRequestJournal();
    park.release();
    ASSERT_EQ(writer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_NE(writer.get().find("is Removing in the catalog"), String::npos);
    EXPECT_EQ(backend->getCount(layout.refCatalogKey()), catalog_gets);
    EXPECT_FALSE(journalHasLogPut(backend, log_prefix));
    EXPECT_FALSE(store->resolveRef(ns, "owned"));

    EXPECT_NO_THROW(updatePublishedAt(store, live_ns));
    EXPECT_TRUE(store->resolveRef(live_ns, "owned"));
}

namespace
{

/// A fragment of the warning logged when a runtime is closed for a row read as `Removing`.
constexpr std::string_view kRemovingLatchedWarning = "its catalog row is Removing";

}

/// An ordinary drop closes its own lane first, so the reads of its `Removing` row that follow log nothing.
TEST(CASRefWriterNamespaceRemoval, OrdinaryDropLogsNoRemovingWarning)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/ordinary_drop_logs_nothing"};
    publishEmptyPart(store, ns, "owned");

    DB::Cas::tests::ScopedLogCapture capture("CasRefLedger", "warning");
    store->dropNamespace(ns);
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
    Gc gc(store, UInt128{1});
    EXPECT_TRUE(gc.runRegularRound().acquired_lease);
    EXPECT_EQ(capture.count(kRemovingLatchedWarning), 0u) << capture.captured();
}

/// The same with the GC round first, so the latch of `reconcileCatalogCut` meets the closed lane.
TEST(CASRefWriterNamespaceRemoval, OrdinaryDropLogsNoRemovingWarningWhenGcReadsTheRowFirst)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/ordinary_drop_gc_first_logs_nothing"};
    publishEmptyPart(store, ns, "owned");

    DB::Cas::tests::ScopedLogCapture capture("CasRefLedger", "warning");
    store->dropNamespace(ns);
    Gc gc(store, UInt128{1});
    EXPECT_TRUE(gc.runRegularRound().acquired_lease);
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
    EXPECT_EQ(capture.count(kRemovingLatchedWarning), 0u) << capture.captured();
}

/// A row turned `Removing` under an open lane is the stuck state: closing that lane logs once.
TEST(CASRefWriterNamespaceRemoval, RowTurnedRemovingUnderAnOpenLaneLogsOnce)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removing_under_open_lane_logs_once"};
    publishEmptyPart(store, ns, "owned");
    setCatalogRowRemovingForTest(backend, layout, *lifeIfCatalogedForTest(backend, layout, ns));

    DB::Cas::tests::ScopedLogCapture capture("CasRefLedger", "warning");
    Gc gc(store, UInt128{1});
    EXPECT_TRUE(gc.runRegularRound().acquired_lease);
    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns));
    EXPECT_TRUE(gc.runRegularRound().acquired_lease);
    EXPECT_EQ(capture.count(kRemovingLatchedWarning), 1u) << capture.captured();
}

/// A row that turns `Removing` while a cold write's recovery walks the table: the recovery installs, and its
/// catalog confirmation closes the lane before the write is queued.
TEST(CASRefWriterRecovery, RemovingRowSeenByTheConfirmationClosesTheLane)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/removing_under_recovery"});
    const String log_prefix = layout.namespaceStreamPrefix(life) + "_log/";
    EraseDuringRecovery erase;
    auto store = openPoolWithConfig(backend, erase.config());
    const uint64_t installs_before = store->recoveryInstallCountForTest();
    const auto update_published_at = [&]
    {
        store->updateRefPublishedAt(life.ns, "part_1", [](RefPublishedAtUpdate & update) { update.published_at_ms = 17; });
    };

    DB::Cas::tests::ScopedLogCapture capture("CasRefLedger", "warning");
    erase.arm([&] { setCatalogRowRemovingForTest(backend, layout, life); });
    backend->clearRequestJournal();
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing in the catalog", update_published_at);
    EXPECT_TRUE(erase.fired());
    EXPECT_TRUE(store->refTableRecoveredForTest(life.ns));
    EXPECT_EQ(store->recoveryInstallCountForTest(), installs_before + 1);
    EXPECT_FALSE(journalHasLogPut(backend, log_prefix));
    EXPECT_FALSE(store->resolveRef(life.ns, "part_1"));
    EXPECT_TRUE(store->listRefs(life.ns).empty());

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing in the catalog", update_published_at);
    Gc gc(store, UInt128{1});
    EXPECT_TRUE(gc.runRegularRound().acquired_lease);
    EXPECT_FALSE(journalHasLogPut(backend, log_prefix));
    EXPECT_EQ(capture.count(kRemovingLatchedWarning), 1u) << capture.captured();
}

/// A cut read before GC erased life L still shows L `Removing`; it must not close the open runtime of a
/// successor life of the same name.
TEST(CASRefWriterNamespaceRemoval, StaleCutDoesNotCloseASuccessorOfTheSameName)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_max_defer_rounds = 0;
    config.ref_table_cache_bytes = 0;   /// unbounded: the successor runtime stays resident
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/stale_cut_successor"};
    publishWithProductionBirth(store, ns, "owned");
    const NamespaceLifeId predecessor = *lifeIfCatalogedForTest(backend, layout, ns);
    store->dropNamespace(ns);
    const CasRefCatalog::Snapshot stale_cut = readCatalogForTest(backend, layout);
    ASSERT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Removing);

    store->renewWatermarkOnce();
    Gc gc(store, UInt128{1});
    for (int round = 0; round < 16 && lifeIfCatalogedForTest(backend, layout, ns); ++round)
    {
        EXPECT_TRUE(runRegularRoundReclaiming(gc).acquired_lease);
        store->renewWatermarkOnce();
    }
    ASSERT_FALSE(lifeIfCatalogedForTest(backend, layout, ns)) << "GC did not erase the predecessor row";

    publishWithProductionBirth(store, ns, "owned");
    const NamespaceLifeId successor = *lifeIfCatalogedForTest(backend, layout, ns);
    ASSERT_NE(successor.incarnation, predecessor.incarnation);
    ASSERT_EQ(store->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{successor});
    ASSERT_TRUE(store->refTableCachedForTest(ns));
    const uint64_t runtime_identity = store->refTableRuntimeIdentityForTest(ns);

    /// A closed successor would also be detached here, since the stale cut lacks its life, and a write would
    /// then commit through a fresh runtime; the identity tells the two apart.
    store->reconcileRefCatalogCut(stale_cut);
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), runtime_identity);
    EXPECT_NO_THROW(updatePublishedAt(store, ns));
    EXPECT_TRUE(store->resolveRef(ns, "owned"));
}

/// The way out of a row left `Removing` under an open lane that acknowledged appends: a `DROP` on this pool
/// finishes the removal, then GC erases the row and deletes the objects of the life.
TEST(CASRefWriterNamespaceRemoval, DropFinishesARowTurnedRemovingUnderAnOpenLaneAndGcReclaimsIt)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_max_defer_rounds = 0;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/drop_finishes_removing_under_open_lane"};
    const ManifestId owned_id = publishEmptyPart(store, ns, "owned");
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);

    setCatalogRowRemovingForTest(backend, layout, life);
    const String payload = "late-blob-body";
    const BlobRef blob = DB::Cas::tests::idOf(payload);
    ManifestEntry entry;
    entry.path = "data.bin";
    entry.placement = EntryPlacement::Blob;
    entry.ref = blob;
    entry.blob_size = payload.size();
    auto build = startBuildFor(store, ns, "late");
    const ManifestId late_id = build->stageManifest({entry});
    build->precommitAdd(ns, "late", late_id);
    build->putBlob(blob, BlobSource::fromString(payload));
    build->promote(ns, "late", build->buildId(), late_id);
    build.reset();
    ASSERT_TRUE(store->resolveRef(ns, "late"));

    DropNamespaceStats stats;
    ASSERT_NO_THROW(stats = store->dropNamespace(ns));
    EXPECT_EQ(stats.committed_refs, 2u);
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));

    store->renewWatermarkOnce();
    Gc gc(store, UInt128{1});
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    for (int round = 0; round < 16; ++round)
    {
        EXPECT_TRUE(runRegularRoundReclaiming(gc).acquired_lease);
        store->renewWatermarkOnce();
        NamespaceJanitor(requests, layout, 100).runOnePage(false, [] { return true; });
    }

    EXPECT_FALSE(lifeIfCatalogedForTest(backend, layout, ns));
    EXPECT_FALSE(readOf(backend, layout.refCkptKey(life)));
    EXPECT_TRUE(listLogIdsForTest(*backend, layout, ns).empty());
    EXPECT_FALSE(readOf(backend, layout.manifestKey(owned_id)));
    EXPECT_FALSE(readOf(backend, layout.manifestKey(late_id)));
    EXPECT_FALSE(readOf(backend, layout.blobKey(blob)));
    EXPECT_FALSE(readOf(backend, layout.blobMetaKey(blob)));
}

/// spec §Namespace Removal (writer, line 666): "After the transaction is durable, it applies the same
/// operations to memory, cancels local builds, and rejects further ordinary mutations." An in-flight
/// build for the removed namespace must be cancelled once (and only once) the removal is durable: its
/// next operation throws (ABORTED, from requireAlive) rather than promoting a fresh committed ref into
/// the just-removed namespace.
TEST(CASRefWriterNamespaceRemoval, DropNamespaceCancelsInFlightBuildAndNextOpThrows)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/remove_cancels_build"};

    publishEmptyPart(store, ns, "committed");   /// births the table + one committed ref

    /// An in-flight build for ns: staged + precommit-added, never promoted.
    auto build = startBuildFor(store, ns, "inflight");
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, "inflight", id);

    store->dropNamespace(ns);

    /// The build is cancelled: EVERY subsequent operation fails fast at `requireAlive` with
    /// NETWORK_ERROR (fix #37 phase 2's CAS write-retry-later reroute). `stageManifest` is the
    /// discriminator -- it has NO namespace-lifecycle gate, so an UN-cancelled build would happily
    /// execute it (staging more debris into a dead namespace); only cancellation stops it.
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { build->stageManifest({}); });
    /// And it certainly cannot promote a fresh committed ref into the removed namespace (the important
    /// invariant -- though the old WPromote "precommit removed" guard also blocked this, less directly).
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { build->promote(ns, "inflight", build->buildId(), id); });

    /// The cancelled build did not recreate anything in the removed namespace.
    EXPECT_FALSE(store->resolveRef(ns, "inflight").has_value());
    EXPECT_FALSE(store->resolveRef(ns, "committed").has_value()) << "the whole namespace was removed";
}

/// The catalog transition precedes the terminal append. If that append is unresolved, the namespace
/// remains `Removing`, positive ownership is refused, and a retry of the same removal resolves the wedge.
TEST(CASRefWriterNamespaceRemoval, RemovalAppendFailureLeavesRemovingAndRetryCompletes)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/remove_fault_keeps_build"};

    publishEmptyPart(store, ns, "committed");

    auto build = startBuildFor(store, ns, "inflight");
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, "inflight", id);

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropNamespace(ns); });

    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Removing);
    EXPECT_FALSE(store->resolveRef(ns, "committed"))
        << "a fresh name lookup must not expose a catalog-Removing life";
    /// The build was NOT cancelled: a non-append operation (`stageManifest` -- it never touches the now
    /// wedged ref-append lane) still succeeds; it would throw ABORTED had the build been cancelled.
    EXPECT_NO_THROW(build->stageManifest({}));
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&]
    {
        build->promote(ns, "inflight", build->buildId(), id);
    });

    EXPECT_NO_THROW(store->dropNamespace(ns));
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { build->stageManifest({}); });
}

/// `namespaceStillLogicallyPresent` must stay `true` for the entire window between the catalog's
/// durable `Live -> Removing` transition and the terminal `remove_namespace` append actually landing --
/// the crash-shaped case the fix exists for. Reuses the injected stream-write fault shape from
/// `RemovalAppendFailureLeavesRemovingAndRetryCompletes`.
TEST(CASRefWriterNamespaceRemoval, PresenceProbeStaysTrueThroughRemovingUntilTerminalRetrySucceeds)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/presence_removing_no_terminal"};

    publishEmptyPart(store, ns, "committed");
    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns));

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropNamespace(ns); });

    ASSERT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Removing);
    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns))
        << "the catalog transitioned but the terminal append never landed -- cleanup is unproven";

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns))
        << "the retried removal's terminal is now durable";
}

/// A `Creating` row is conservative in both directions -- present, and removal refuses to cancel it
/// while its creator fence cannot be proven dead, then succeeds once a terminal certificate (here, a
/// GC-fenced lease for the same server root) makes the fence provably terminal.
TEST(CASRefWriterNamespaceRemoval, PresenceProbeCreatingIsPresentAndRemovalWaitsForCreatorFenceTerminality)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/presence_still_creating"};

    CatalogEntry entry;
    entry.ns = ns;
    entry.state = NsState::Creating;
    entry.incarnation = UInt128(99);
    entry.creator = CreatorFence{.server_root_id = "srv1", .writer_epoch = store->liveWriterEpoch(), .fence_generation = 1};
    casAdmitEntryForTest(backend, layout, 1, entry);

    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns));

    /// The creator fence names an unmounted server root: `isCreatorFenceTerminal` cannot certify it
    /// dead (absence proves nothing), so removal fails closed rather than cancelling a `Creating` row a
    /// live writer might still publish into.
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { store->dropNamespace(ns); });
    EXPECT_EQ(catalogEntryOrThrow(backend, layout, ns).state, NsState::Creating);
    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns));

    /// Publish a GC-fenced lease for the SAME server root -- one of `isCreatorFenceTerminal`'s accepted
    /// certificates -- and removal now cancels the row outright (no `Removing` transition for a
    /// namespace that never reached `Live`).
    MountLease dead;
    dead.writer_epoch = store->liveWriterEpoch();
    dead.gc_fenced = true;
    dead.seq = 1;
    dead.write_attempt_id = UInt128{1};
    createRaw(backend, layout.mountKey("srv1"), encodeMountLease(dead));

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
}

/// A "no catalog row" observation must never be turned into `false` by a race. Pausing the probe
/// right after its first catalog read and admitting a fresh `Creating` row before it resumes must
/// answer present -- the second read sees the born row; a stale absent answer is the one forbidden
/// outcome. A namespace absent from both reads legitimately settles on absent.
TEST(CASRefWriterNamespaceRemoval, PresenceProbeNoRowObservationRevalidatesRatherThanRacingToAbsent)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace racing{"srv1/presence_no_row_races_birth"};
    const RootNamespace stable{"srv1/presence_no_row_stays_absent"};

    std::mutex mutex;
    std::condition_variable cv;
    bool paused = false;
    bool resume = false;
    store->setNamespacePresenceProbeAfterFirstReadHookForTest([&]
    {
        std::unique_lock lock(mutex);
        paused = true;
        cv.notify_all();
        cv.wait(lock, [&] { return resume; });
    });

    std::exception_ptr raced_error;
    bool raced_answer = false;
    std::thread racer([&]
    {
        try
        {
            raced_answer = store->namespaceStillLogicallyPresent(racing);
        }
        catch (...)
        {
            raced_error = std::current_exception();
        }
    });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return paused; });
    }

    CatalogEntry born;
    born.ns = racing;
    born.state = NsState::Creating;
    born.incarnation = UInt128(1234);
    born.creator = CreatorFence{.server_root_id = "srv1", .writer_epoch = store->liveWriterEpoch(), .fence_generation = 1};
    casAdmitEntryForTest(backend, layout, 1, born);

    {
        std::lock_guard lock(mutex);
        resume = true;
    }
    cv.notify_all();
    racer.join();
    store->setNamespacePresenceProbeAfterFirstReadHookForTest(nullptr);

    if (raced_error)
        std::rethrow_exception(raced_error);
    EXPECT_TRUE(raced_answer) << "a namespace born after the first read must never resolve to a stale absent";

    /// Negative control: an unraced, genuinely absent namespace settles on `false`.
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(stable));
}

/// The starvation regression: proving THIS row absent must not require the WHOLE catalog to hold
/// still. An unrelated namespace admitted between the probe's two reads changes the catalog token and
/// content, yet the target -- absent from both reads -- settles on `false` instead of a retry storm
/// (observed live as a 193/194 retry-later loop under a parallel workload sharing one pool).
TEST(CASRefWriterNamespaceRemoval, PresenceProbeIgnoresUnrelatedCatalogChurnBetweenReads)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace target{"srv1/presence_churn_target_stays_absent"};
    const RootNamespace unrelated{"srv1/presence_churn_unrelated_born"};

    std::mutex mutex;
    std::condition_variable cv;
    bool paused = false;
    bool resume = false;
    store->setNamespacePresenceProbeAfterFirstReadHookForTest([&]
    {
        std::unique_lock lock(mutex);
        paused = true;
        cv.notify_all();
        cv.wait(lock, [&] { return resume; });
    });

    std::exception_ptr probe_error;
    bool answer = true;
    std::thread prober([&]
    {
        try
        {
            answer = store->namespaceStillLogicallyPresent(target);
        }
        catch (...)
        {
            probe_error = std::current_exception();
        }
    });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return paused; });
    }

    CatalogEntry born;
    born.ns = unrelated;
    born.state = NsState::Creating;
    born.incarnation = UInt128(5678);
    born.creator = CreatorFence{.server_root_id = "srv1", .writer_epoch = store->liveWriterEpoch(), .fence_generation = 1};
    casAdmitEntryForTest(backend, layout, 1, born);

    {
        std::lock_guard lock(mutex);
        resume = true;
    }
    cv.notify_all();
    prober.join();
    store->setNamespacePresenceProbeAfterFirstReadHookForTest(nullptr);

    if (probe_error)
        std::rethrow_exception(probe_error);
    EXPECT_FALSE(answer) << "unrelated churn between the two reads must not force a retry or a wrong present";
}

/// Every unreadable or ambiguous observation must throw, never answer `false`. Covers a catalog `GET`
/// failure on the probe's very first read, and a lost mount fence discovered mid-probe. Not covered
/// here: a missing checkpoint for a `Removing` row, and an ambiguous incarnation -- both would need a
/// raw-catalog-write test helper this suite does not currently expose.
TEST(CASRefWriterNamespaceRemoval, PresenceProbeCatalogReadFailurePropagatesRatherThanAnsweringAbsent)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/presence_catalog_read_fault"};

    backend->catalog_fault_key = store->layout().refCatalogKey();
    backend->catalog_gets_before_fault = 0;
    backend->catalog_get_fault_count = 1;
    EXPECT_THROW((void)store->namespaceStillLogicallyPresent(ns), std::runtime_error);
}

TEST(CASRefWriterNamespaceRemoval, PresenceProbeFenceLossPropagatesRatherThanAnsweringAbsent)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/presence_fence_loss"};
    publishEmptyPart(store, ns, "x");

    const String mount_key = store->layout().mountKey("test");
    const auto got = readOf(backend, mount_key);
    ASSERT_TRUE(got);
    MountLease foreign = decodeMountLease(got->bytes);
    foreign.server_uuid = foreign.server_uuid + UInt128{1};
    foreign.seq += 1;
    {
        CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
        CasOperation op = requests.admit();
        ASSERT_TRUE(std::holds_alternative<Committed>(op.replace(mount_key, encodeMountLease(foreign), got->etag, Retry::standard())));
    }
    store->tripMountLost();

    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->namespaceStillLogicallyPresent(ns); });
}

/// Pin all three facade states against each other on one namespace -- `Live` (present, content
/// readable), incomplete `Removing` (present, content deliberately unreadable), and terminal `Removing`
/// (absent, immediately, no GC).
TEST(CASRefWriterNamespaceRemoval, PresenceProbeFacadeConsistencyAcrossRemovalLifecycle)
{
    const CasRequestBudget budget = wedgeTestBudget();

    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend, budget);
    auto clock = VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/presence_facade_consistency"};

    publishEmptyPart(store, ns, "committed");
    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns));
    EXPECT_FALSE(store->listRefs(ns).empty());

    backend->fault_key_substr = layout.namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    driveToTheWedge(*clock, *backend, [&] { store->dropNamespace(ns); });

    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns))
        << "present for cleanup, even though content below is about to prove unreadable";
    EXPECT_FALSE(store->namespaceFilesLifeIfReadable(ns).has_value());
    EXPECT_FALSE(store->resolveRef(ns, "committed").has_value());

    EXPECT_NO_THROW(store->dropNamespace(ns));
    EXPECT_FALSE(store->namespaceStillLogicallyPresent(ns));
    EXPECT_FALSE(store->namespaceFilesLifeIfReadable(ns).has_value());
}

/// Fix-verify review finding: `namespaceStillLogicallyPresent`'s `Removing` branch proved the OBSERVED
/// incarnation's terminal and returned `false` for the name without re-checking whether the catalog had
/// moved on since. Proving one incarnation terminal is not proof the CURRENT logical namespace is
/// absent: GC can delete the now-terminal row and a successor can be born under the same name while the
/// probe's own recovery call (real I/O, no upper bound) is still in flight. Drives that exact
/// interleaving deterministically via the terminal-proven hook: pause right after the predecessor's
/// terminal is proven, drain GC to actually delete its row, birth a successor under the same name, then
/// resume and require `true` (present) -- never the stale `false` the unfixed probe would answer.
TEST(CASRefWriterNamespaceRemoval, PresenceProbeRevalidatesAfterTerminalProvenRatherThanRacingToStaleAbsent)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.gc_fold_max_defer_rounds = 8;
    config.ref_table_cache_bytes = 0;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/presence_terminal_revalidate"};
    const UInt128 gc_id = hexToU128("00000000000000000000000000000001");

    const auto catalog_entry = [&]() -> std::optional<CatalogEntry>
    {
        const RefCatalog catalog = readCatalogForTest(backend, layout).catalog;
        const auto it = std::find_if(catalog.entries.begin(), catalog.entries.end(), [&](const CatalogEntry & entry)
        {
            return entry.ns == ns;
        });
        return it == catalog.entries.end() ? std::nullopt : std::optional<CatalogEntry>{*it};
    };

    /// `publishEmptyPart` pins its catalog entry to `fixture::fixtureLife(ns)`, a life derived from
    /// `ns` alone -- the SAME value every time for the same name, which is exactly wrong for a test
    /// whose whole point is that the successor's incarnation must differ from the predecessor's.
    /// `publishWithProductionBirth` goes through the real birth path (`resolveNamespaceLife`'s random
    /// mint), so both incarnations below are independently random.
    publishWithProductionBirth(store, ns, "predecessor");
    const std::optional<CatalogEntry> predecessor = catalog_entry();
    ASSERT_TRUE(predecessor.has_value());

    Gc gc(store, gc_id);
    store->dropNamespace(ns);   /// terminal durable; catalog row still Removing until GC deletes it

    /// Pause the probe right after it proves the predecessor's terminal, before its revalidation read.
    std::mutex mutex;
    std::condition_variable cv;
    bool paused = false;
    bool resume = false;
    store->setNamespacePresenceProbeAfterTerminalProvenHookForTest([&]
    {
        std::unique_lock lock(mutex);
        paused = true;
        cv.notify_all();
        cv.wait(lock, [&] { return resume; });
    });

    std::optional<bool> probe_result;
    std::exception_ptr probe_error;
    std::thread prober([&]
    {
        try
        {
            probe_result = store->namespaceStillLogicallyPresent(ns);
        }
        catch (...)
        {
            probe_error = std::current_exception();
        }
    });
    /// A fatal assertion below (predecessor/successor state, GC round shape) must not skip joining
    /// `prober` -- it is still blocked on `cv` at that point, and destructing a joinable `std::thread`
    /// calls `std::terminate`, aborting the whole binary and hiding every test queued after this one.
    bool prober_joined = false;
    SCOPE_EXIT({
        if (!prober_joined)
        {
            {
                std::lock_guard lock(mutex);
                resume = true;
            }
            cv.notify_all();
            prober.join();
            store->setNamespacePresenceProbeAfterTerminalProvenHookForTest(nullptr);
        }
    });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return paused; });
    }

    /// While the probe is paused: drain GC to actually delete the predecessor's catalog row (fold the
    /// terminal, then a drain-only round to adopt the evidence and delete the row -- same two-round
    /// shape `SameNameSameWriterEpochRebirth...` uses), then birth a successor under the SAME name. The
    /// row must be gone before a fresh creation is admitted at all, so this also proves the row really
    /// was deleted, not merely that the test raced ahead of production's own invariants.
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred) << "the terminal delta must fold";
    ASSERT_TRUE(runRegularRoundReclaiming(gc).deferred) << "the drain-only round must adopt the evidence seal";
    ASSERT_FALSE(catalog_entry().has_value()) << "control: the predecessor's row is really gone before rebirth";
    publishWithProductionBirth(store, ns, "successor");
    const std::optional<CatalogEntry> successor = catalog_entry();
    ASSERT_TRUE(successor.has_value());
    ASSERT_NE(successor->incarnation, predecessor->incarnation);

    {
        std::lock_guard lock(mutex);
        resume = true;
    }
    cv.notify_all();
    prober.join();
    store->setNamespacePresenceProbeAfterTerminalProvenHookForTest(nullptr);
    prober_joined = true;

    ASSERT_FALSE(probe_error) << "a successor born under the same name must never surface as an error";
    ASSERT_TRUE(probe_result.has_value());
    EXPECT_TRUE(*probe_result)
        << "the predecessor's proven terminal must not answer false once a successor occupies its name";
}

/// `StorageJoin`/`StorageSet::truncate` call `disk->removeRecursive(path)` then `disk->createDirectories
/// (path)`. `createDirectories` is a CAS no-op (`ContentAddressedTransaction::createDirectory` only
/// checks write admission, it never touches the catalog), so the actual re-mint happens lazily on the
/// FIRST subsequent write, which resolves through `namespaceLife` exactly like this test does directly.
/// Right after `TRUNCATE` the catalog row is still `Removing` -- GC has not yet folded and deleted it --
/// so that first write throws a typed retry-later error rather than silently wedging or corrupting
/// anything: the same self-healing window the presence-probe revalidation above depends on. Before the
/// `existsDirectory` fix, the directory never reported as present in the first place, so `TRUNCATE`
/// silently skipped `removeRecursive` entirely and the table kept its OLD contents -- a different,
/// quieter wrong answer than this one, not a newly introduced break.
TEST(CASRefWriterNamespaceRemoval, FilesOnlyNamespaceTruncateThrowsRetryLaterUntilGcReclaimsThenRebirths)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.gc_fold_max_defer_rounds = 8;
    config.ref_table_cache_bytes = 0;
    auto store = openPoolWithConfig(backend, config);
    const RootNamespace ns{"srv1/truncate_retry_then_rebirth"};
    const UInt128 gc_id = hexToU128("00000000000000000000000000000002");

    /// Birth a files-only namespace: `StorageJoin`/`StorageSet` never publish a MergeTree part, their
    /// table root only ever carries plain table files (`putNamespaceFile`'s shape, not a manifest ref).
    const NamespaceLifeId predecessor_life = store->namespaceLife(ns);
    store->putNamespaceFile(predecessor_life, "data.bin", "predecessor-contents");

    Gc gc(store, gc_id);
    store->dropNamespace(ns);   /// the TRUNCATE-shaped removeRecursive: terminal durable, row still Removing

    /// The very next write CAS would attempt (the `createDirectories` no-op already ran; this is the
    /// first real write) must not be told the namespace is gone, and must not silently mint into a
    /// row still occupied by the predecessor -- it throws retry-later.
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->namespaceLife(ns); });

    /// Drain GC (fold the terminal, then a drain-only round to delete the now-evidenced row) -- same
    /// two-round shape the presence-probe revalidation test above uses.
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred) << "the terminal delta must fold";
    ASSERT_TRUE(runRegularRoundReclaiming(gc).deferred) << "the drain-only round must adopt the evidence seal";

    /// Self-healed: the same logical name now mints a fresh incarnation and accepts writes again,
    /// exactly what a retried `INSERT` (or a retried `TRUNCATE`) after the CAS write's retry-later gets.
    const NamespaceLifeId successor_life = store->namespaceLife(ns);
    EXPECT_NE(successor_life.incarnation, predecessor_life.incarnation);
    store->putNamespaceFile(successor_life, "data.bin", "successor-contents");
    const auto successor_contents = store->getNamespaceFile(successor_life, "data.bin");
    ASSERT_TRUE(successor_contents.has_value());
    EXPECT_EQ(*successor_contents, "successor-contents");
}

/// Cancellation is namespace-scoped: dropping namespace N must not cancel an in-flight build targeting a
/// DIFFERENT namespace M -- that build promotes normally.
TEST(CASRefWriterNamespaceRemoval, DropNamespaceDoesNotCancelBuildsInOtherNamespaces)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns_dropped{"srv1/remove_me"};
    const RootNamespace ns_other{"srv1/keep_me"};

    publishEmptyPart(store, ns_dropped, "x");

    /// An in-flight build in a DIFFERENT namespace.
    auto other_build = startBuildFor(store, ns_other, "y");
    const ManifestId id = other_build->stageManifest({});
    other_build->precommitAdd(ns_other, "y", id);

    store->dropNamespace(ns_dropped);

    /// The other namespace's build is untouched: it promotes successfully and its ref resolves.
    EXPECT_NO_THROW(other_build->promote(ns_other, "y", other_build->buildId(), id));
    EXPECT_TRUE(store->resolveRef(ns_other, "y").has_value());
}

/// A writer-side create/resolution cannot reuse the predecessor while its catalog row is `Removing`.
/// Both the resident-runtime and fresh-runtime paths return typed retry-later without a durable write.
TEST(CASRefWriterNamespaceRemoval, CreateAgainstRemovingRetriesWithoutMutation)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const RootNamespace ns{"srv1/create-while-removing"};

    {
        auto store = openPool(backend);
        publishEmptyPart(store, ns, "predecessor");
        store->dropNamespace(ns);

        backend->resetCounts();
        expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->namespaceLife(ns); });
        EXPECT_EQ(backend->putTotal(), 0u);
        EXPECT_EQ(backend->putOverwriteTotal(), 0u);
        EXPECT_EQ(backend->writeTotal(), 0u);
    }

    auto fresh_store = openPool(backend);
    backend->resetCounts();
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)fresh_store->namespaceLife(ns); });
    EXPECT_EQ(backend->putTotal(), 0u);
    EXPECT_EQ(backend->putOverwriteTotal(), 0u);
    EXPECT_EQ(backend->writeTotal(), 0u);
}

/// Same-name rebirth must not inherit the predecessor's physical life or folded cursor even when the
/// writer mount and its per-name runtime stay resident throughout the complete real removal sequence.
TEST(CASRefWriterNamespaceRemoval, SameNameSameWriterEpochRebirthInvalidatesResidentLifeAndStartsAtZeroCoverage)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.gc_fold_max_defer_rounds = 8;
    config.ref_table_cache_bytes = 0;   /// unbounded: no eviction can explain a fresh resolution
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/same-name-rebirth"};
    const UInt128 gc_id = hexToU128("00000000000000000000000000000001");

    const auto publish_without_fixture_admission = [&](const String & ref)
    {
        PartWriteInfo info;
        info.intended_namespace = ns;
        info.intended_ref = ns.string() + "/" + ref;
        auto build = store->beginPartWrite(info);
        const ManifestId id = build->stageManifest({});
        build->precommitAdd(ns, ref, id);
        build->promote(ns, ref, build->buildId(), id);
    };
    const auto catalog_entry = [&]() -> std::optional<CatalogEntry>
    {
        const RefCatalog catalog = readCatalogForTest(backend, layout).catalog;
        const auto it = std::find_if(catalog.entries.begin(), catalog.entries.end(), [&](const CatalogEntry & entry)
        {
            return entry.ns == ns;
        });
        return it == catalog.entries.end() ? std::nullopt : std::optional<CatalogEntry>{*it};
    };

    publish_without_fixture_admission("predecessor");
    const CatalogEntry predecessor = *catalog_entry();
    const uint64_t writer_epoch = store->liveWriterEpoch();
    ASSERT_EQ(store->refTableLifeForTest(ns)->incarnation, predecessor.incarnation);
    const uint64_t runtime_identity = store->refTableRuntimeIdentityForTest(ns);
    ASSERT_NE(runtime_identity, 0u);

    Gc gc(store, gc_id);
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);
    GcState state = decodeGcState(readOf(backend, layout.gcStateKey())->bytes);
    CasFoldSeal seal = decodeFoldSeal(readOf(backend, layout.foldSealKey(state.snap_generation, state.snap_attempt))->bytes);
    const auto predecessor_row = seal.ref_lives.find(predecessor.incarnation);
    ASSERT_NE(predecessor_row, seal.ref_lives.end());
    ASSERT_NE(predecessor_row->second.coverage.last_folded_ref_id, RefTxnId{});

    const uint64_t puts_before_drop = backend->putTotal();
    store->dropNamespace(ns);
    ASSERT_GT(backend->putTotal(), puts_before_drop)
        << "control: the real removal call returned after durably writing its terminal artifacts";
    std::optional<RefTxnId> terminal_id;
    for (const ListedKey & listed : listForTest(backend,
        layout.namespaceStreamPrefix(NamespaceLifeId::fromCatalogEntry(ns, predecessor.incarnation)),
        "", 1000).keys)
    {
        const auto parsed = layout.parseRefObjectKey(listed.key);
        if (parsed && parsed->kind == RefObjectKind::Log
            && (!terminal_id || *terminal_id < parsed->txn_id))
            terminal_id = parsed->txn_id;
    }
    ASSERT_TRUE(terminal_id.has_value());
    const auto terminal_body = readOf(backend, layout.refLogKey(
        NamespaceLifeId::fromCatalogEntry(ns, predecessor.incarnation), *terminal_id));
    ASSERT_TRUE(terminal_body.has_value());
    const RefLogTxn terminal = decodeRefLogTxn(
        openObject(FormatId::RefLog, terminal_body->bytes), ns.string(), *terminal_id);
    ASSERT_FALSE(terminal.ops.empty());
    ASSERT_EQ(terminal.ops.back().kind, RefOpKind::RemoveNamespace)
        << "control: the newest old-life log is the production terminal record";
    const std::optional<CatalogEntry> removing = catalog_entry();
    ASSERT_TRUE(removing.has_value());
    ASSERT_EQ(removing->state, NsState::Removing)
        << "the real terminal returned durable, but its catalog row stayed Live";
    ASSERT_EQ(removing->incarnation, predecessor.incarnation);
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), runtime_identity)
        << "the removal path must invalidate the resident runtime's life, not pass through eviction";

    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred) << "the terminal delta must fold";
    state = decodeGcState(readOf(backend, layout.gcStateKey())->bytes);
    seal = decodeFoldSeal(readOf(backend, layout.foldSealKey(state.snap_generation, state.snap_attempt))->bytes);
    ASSERT_TRUE(seal.ref_lives.at(predecessor.incarnation).cleanup_evidence.has_value());

    const RoundReport drain = runRegularRoundReclaiming(gc);
    ASSERT_TRUE(drain.deferred) << "the drain-only idle invocation must leave the evidence seal adopted";
    ASSERT_FALSE(catalog_entry().has_value());
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u)
        << "catalog deletion must detach the predecessor from the name slot";

    publish_without_fixture_admission("successor");
    const CatalogEntry successor = *catalog_entry();
    ASSERT_EQ(successor.ns, predecessor.ns) << "the exact same logical namespace must be reused";
    ASSERT_NE(successor.incarnation, predecessor.incarnation);
    ASSERT_EQ(store->liveWriterEpoch(), writer_epoch) << "rebirth must use the same mounted writer epoch";
    ASSERT_NE(store->refTableRuntimeIdentityForTest(ns), runtime_identity)
        << "rebirth must publish a distinct successor runtime, not reset the predecessor";
    ASSERT_EQ(store->refTableLifeForTest(ns)->incarnation, successor.incarnation);

    const NamespaceLifeId successor_life = NamespaceLifeId::fromCatalogEntry(ns, successor.incarnation);
    const ListPage successor_stream = listForTest(backend, layout.namespaceStreamPrefix(successor_life), "", 1000);
    ASSERT_FALSE(successor_stream.keys.empty()) << "the real successor writer produced foldable stream work";
    std::vector<GcPhaseRecord> successor_phases;
    gc.setPhaseSink([&](const GcPhaseRecord & phase) { successor_phases.push_back(phase); });
    const RoundReport successor_round = runRegularRoundReclaiming(gc);
    const auto decision = std::find_if(successor_phases.begin(), successor_phases.end(), [](const GcPhaseRecord & phase)
    {
        return phase.phase == gcPhaseName(GcPhase::PlanFold);
    });
    ASSERT_NE(decision, successor_phases.end());
    ASSERT_FALSE(successor_round.deferred)
        << "successor stream keys=" << successor_stream.keys.size()
        << ", namespaces_changed=" << decision->metrics.at(GcKey::namespaces_changed)
        << ", removed_namespace_ref_lives_listed=" << decision->metrics.at(GcKey::removed_namespace_ref_lives_listed);
    state = decodeGcState(readOf(backend, layout.gcStateKey())->bytes);
    seal = decodeFoldSeal(readOf(backend, layout.foldSealKey(state.snap_generation, state.snap_attempt))->bytes);
    EXPECT_FALSE(seal.ref_lives.contains(predecessor.incarnation));
    const auto successor_row = seal.ref_lives.find(successor.incarnation);
    ASSERT_NE(successor_row, seal.ref_lives.end());
    EXPECT_EQ(successor_row->second.coverage.last_folded_ref_id.writer_epoch, writer_epoch);
    EXPECT_EQ(successor_row->second.coverage.last_folded_ref_id.ref_sequence, 2u)
        << "the successor starts at its own birth+publish stream, not the predecessor's cursor";
    for (const String & key : backend->touchedKeys())
        EXPECT_EQ(key.find("/_cleanup/"), String::npos) << key;
}

/// Losing the response to an erase that committed must not strand the same resident writer runtime
/// behind its old removal-admission gate. A complete resolution read proves the exact old row absent,
/// so the same name can be born immediately under a fresh incarnation without inheriting coverage.
TEST(CASRefWriterNamespaceRemoval, CommitThenThrowEraseResolvesAndRebindsResidentRuntimeImmediately)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removal-erase-lost-response"};
    Gc gc(store, UInt128{101});
    const CompletedRemovingFixture ready = prepareResidentRemovalForDrain(store, backend, ns, gc);

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::CommitThenThrow;
    EXPECT_NO_THROW((void)runRegularRoundReclaiming(gc));

    const RefCatalog after_erase = readCatalogForTest(backend, layout).catalog;
    EXPECT_TRUE(std::none_of(after_erase.entries.begin(), after_erase.entries.end(), [&](const CatalogEntry & entry)
    {
        return entry.ns == ns && entry.incarnation == ready.predecessor.incarnation;
    }));
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);

    EXPECT_NO_THROW(publishWithProductionBirth(store, ns, "successor"));
    const CatalogEntry successor = catalogEntryOrThrow(backend, layout, ns);
    EXPECT_NE(successor.incarnation, ready.predecessor.incarnation);
    EXPECT_EQ(store->liveWriterEpoch(), ready.writer_epoch);
    EXPECT_NE(store->refTableRuntimeIdentityForTest(ns), ready.runtime_identity);

    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred);
    const GcState state = decodeGcState(readOf(backend, layout.gcStateKey())->bytes);
    const CasFoldSeal seal = decodeFoldSeal(
        readOf(backend, layout.foldSealKey(state.snap_generation, state.snap_attempt))->bytes);
    EXPECT_FALSE(seal.ref_lives.contains(ready.predecessor.incarnation));
    ASSERT_TRUE(seal.ref_lives.contains(successor.incarnation));
    EXPECT_EQ(seal.ref_lives.at(successor.incarnation).coverage.last_folded_ref_id,
        (RefTxnId{ready.writer_epoch, 2}));
}

/// If another actor wins the erase race by replacing the exact old row, `EntryChanged` still proves
/// the predecessor life dead and must invalidate its resident runtime.
TEST(CASRefWriterNamespaceRemoval, OtherWinnerReplacementInvalidatesExactPredecessorLife)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removal-other-winner-replacement"};
    Gc gc(store, UInt128{102});
    const CompletedRemovingFixture ready = prepareResidentRemovalForDrain(store, backend, ns, gc);

    const CatalogEntry replacement{
        .ns = ns,
        .state = NsState::Live,
        .incarnation = UInt128{0xfeed},
        .creator = std::nullopt};
    ASSERT_NE(replacement.incarnation, ready.predecessor.incarnation);
    const NamespaceLifeId replacement_life = NamespaceLifeId::fromCatalogEntry(ns, replacement.incarnation);
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(replacement_life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = ready.writer_epoch,
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt}, 1)));
    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_replacement_bytes = encodeRefCatalog(RefCatalog{.entries = {replacement}});
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::OtherWriterReplacement;

    EXPECT_NO_THROW((void)runRegularRoundReclaiming(gc));
    EXPECT_EQ(store->namespaceLife(ns), replacement_life);
    EXPECT_NE(store->refTableRuntimeIdentityForTest(ns), ready.runtime_identity);
}

/// Failure to read the catalog while resolving a lost erase response is not success. A later fresh
/// name lookup nevertheless observes the old exact row absent and reconciles the resident runtime.
TEST(CASRefWriterNamespaceRemoval, LaterNameLookupReconcilesAfterEraseResolutionReadFailure)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removal-resolution-read-failure-lookup"};
    Gc gc(store, UInt128{103});
    const CompletedRemovingFixture ready = prepareResidentRemovalForDrain(store, backend, ns, gc);

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::CommitThenThrow;
    backend->catalog_resolution_get_fault_count = 1;
    EXPECT_THROW((void)runRegularRoundReclaiming(gc), std::runtime_error);
    EXPECT_TRUE(readCatalogForTest(backend, layout).catalog.entries.empty());

    std::optional<NamespaceLifeId> successor;
    EXPECT_NO_THROW(successor = store->namespaceLife(ns));
    ASSERT_TRUE(successor.has_value());
    EXPECT_NE(successor->incarnation, ready.predecessor.incarnation);
    EXPECT_NE(store->refTableRuntimeIdentityForTest(ns), ready.runtime_identity);
}

/// The normal post-LIST catalog cut is also a reconciliation point. It repairs a missed local
/// invalidation before any later writer touches the name.
TEST(CASRefWriterNamespaceRemoval, PostListCatalogCutReconcilesMissedEraseInvalidation)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    PoolConfig config;
    config.gc_fold_threshold = 1;
    config.ref_table_cache_bytes = 0;
    auto store = openPoolWithConfig(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"srv1/removal-resolution-read-failure-post-list"};
    Gc gc(store, UInt128{104});
    const CompletedRemovingFixture ready = prepareResidentRemovalForDrain(store, backend, ns, gc);

    backend->catalog_fault_key = layout.refCatalogKey();
    backend->catalog_cas_fault = RefWriterTestBackend::CatalogCasFault::CommitThenThrow;
    backend->catalog_resolution_get_fault_count = 1;
    EXPECT_THROW((void)runRegularRoundReclaiming(gc), std::runtime_error);
    EXPECT_TRUE(readCatalogForTest(backend, layout).catalog.entries.empty());

    EXPECT_NO_THROW((void)runRegularRoundReclaiming(gc));
    EXPECT_NO_THROW(publishWithProductionBirth(store, ns, "successor"));
    EXPECT_NE(catalogEntryOrThrow(backend, layout, ns).incarnation, ready.predecessor.incarnation);
    EXPECT_NE(store->refTableRuntimeIdentityForTest(ns), ready.runtime_identity);
}

/// ===================================================================================
/// Task 11: namespace birth / the recreation gate (spec §Namespace Birth)
/// ===================================================================================

/// The writer assignment site may pin an already-`Live` catalog life, but recovering that empty life
/// performs no catalog or stream mutation. It must install the exact incarnation from the observed row.
TEST(CASRefWriterNamespaceBirth, ExistingLiveCatalogRowPinsExactLifeWithoutMutation)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/existing-live-assignment"};
    casAdmitEntryForTest(backend, store->layout(), 1, CatalogEntry{
        .ns = ns, .state = NsState::Live, .incarnation = UInt128{41}});
    DB::Cas::tests::writeRecoverableCkptForRawFixture(*backend, store->layout(), ns, RefCkpt{
        .life_epoch = store->liveWriterEpoch(),
        .committed_through = std::nullopt,
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt,
    });

    backend->resetCounts();
    const NamespaceLifeId life = store->namespaceLife(ns);
    EXPECT_EQ(life.incarnation, UInt128{41});
    ASSERT_TRUE(store->refTableLifeForTest(ns));
    EXPECT_EQ(store->refTableLifeForTest(ns)->incarnation, UInt128{41});
    EXPECT_EQ(backend->putTotal(), 0u);
    EXPECT_EQ(backend->putOverwriteTotal(), 0u);
    EXPECT_EQ(backend->writeTotal(), 0u);
}

/// A read of a never-born name may observe the catalog, but it must not allocate the local name slot
/// or a life runtime. Otherwise arbitrary read traffic can fill the cache with identity-less runtimes,
/// and a later birth has to mutate one of those objects into a different identity.
TEST(CASRefWriterNamespaceBirth, NeverBornReadAllocatesNoRuntime)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/never-born-read-no-runtime"};

    ASSERT_EQ(store->refTablesCachedCountForTest(), 0u);
    EXPECT_FALSE(store->resolveRef(ns, "missing").has_value());
    EXPECT_EQ(store->refTablesCachedCountForTest(), 0u)
        << "catalog absence must be decided before a runtime is constructed";
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);
}

/// A never-born namespace follows the ordinary catalog-first birth path.
TEST(CASRefWriterNamespaceBirth, BirthFromNeverBornUsesOrdinaryPath)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/virgin"};

    EXPECT_NO_THROW(publishEmptyPart(store, ns, "first"));
    EXPECT_TRUE(store->resolveRef(ns, "first").has_value());
}

/// Coverage gap (Task 13a): the "one op per ref name per batch" cut in `flushRefBatch` (the `seen_refs`
/// guard) had no test after the shard-lane `CasShardQueue.SameRefMutations
/// SplitAcrossFlushes` was retired. Two payload mutations of the SAME committed ref, made co-pending by
/// the pre-carve hook (mirrors `CompatibleMutationsShareOneCreate`), must NOT co-batch: per-request undo
/// validates each op against the pre-batch state, so the batch carries at most one op per ref name and
/// the two flush as two separate `_log` objects.
TEST(CASRefWriterAppendLane, SameRefMutationsSplitAcrossFlushes)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/samerefsplit"};
    publishEmptyPart(store, ns, "a");
    ASSERT_TRUE(store->resolveRef(ns, "a").has_value());

    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    store->setRefPreCarveHookForTest([&]
    {
        std::unique_lock lk(m);
        if (entered)
            return;   /// only the leader's own first carve blocks; the second flush proceeds
        entered = true;
        cv.notify_all();
        cv.wait(lk, [&] { return store->refQueuePendingForTest(ns) >= 2; });
    });

    const uint64_t put_before = backend->putTotal();
    std::thread t_a([&] { store->updateRefPublishedAt(ns, "a", [](RefPublishedAtUpdate & r) { r.published_at_ms = 1; }); });
    {
        std::unique_lock lk(m);
        cv.wait(lk, [&] { return entered; });
    }
    std::thread t_b([&] { store->updateRefPublishedAt(ns, "a", [](RefPublishedAtUpdate & r) { r.published_at_ms = 2; }); });
    while (store->refQueuePendingForTest(ns) < 2)
        std::this_thread::yield();
    cv.notify_all();
    t_a.join();
    t_b.join();
    store->setRefPreCarveHookForTest(nullptr);

    EXPECT_EQ(backend->putTotal(), put_before + 2) << "same-ref mutations must flush as two separate logs";
    /// Neither mutation was lost or corrupted -- the ref still resolves with one of the two writes.
    const auto resolved = store->resolveRef(ns, "a");
    ASSERT_TRUE(resolved.has_value());
    EXPECT_TRUE(resolved->published_at_ms == 1 || resolved->published_at_ms == 2);
}

namespace
{

/// The two ops of an owner move `src` -> `dst` of the committed manifest `m`.
std::vector<RefOp> ownerMoveOps(const String & src, const String & dst, const ManifestRef & m)
{
    RefOp move;
    move.kind = RefOpKind::OwnerTransition;
    move.old_binding = RefOwnerBinding{RefOwnerKind::Committed, src, m};
    move.new_binding = RefOwnerBinding{RefOwnerKind::Committed, dst, m};
    return {move};
}

/// An add/remove precommit pair on `ref`: ordinary ref-scoped work that leaves the live state unchanged.
std::vector<RefOp> precommitPairOps(const String & ref, uint64_t epoch)
{
    const ManifestRef m{epoch, 1, 1};
    RefOp add;
    add.kind = RefOpKind::OwnerTransition;
    add.new_binding = RefOwnerBinding{RefOwnerKind::Precommit, ref, m};
    RefOp remove;
    remove.kind = RefOpKind::OwnerTransition;
    remove.old_binding = RefOwnerBinding{RefOwnerKind::Precommit, ref, m};
    return {add, remove};
}

/// Queues `first` as the parked leader's own item and `second` behind it, releases the leader once both
/// are pending, and returns how many ref-log objects the two mutations needed.
uint64_t logObjectsForTwoQueuedMutations(
    const PoolPtr & store, const std::shared_ptr<CountingBackend> & backend, const RootNamespace & ns,
    std::function<void()> first, std::function<void()> second)
{
    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    store->setRefPreCarveHookForTest([&]
    {
        std::unique_lock lk(m);
        if (entered)
            return;
        entered = true;
        cv.notify_all();
        cv.wait(lk, [&] { return store->refQueuePendingForTest(ns) >= 2; });
    });
    const uint64_t put_before = backend->putTotal();
    std::thread t_first(first);
    {
        std::unique_lock lk(m);
        cv.wait(lk, [&] { return entered; });
    }
    std::thread t_second(second);
    while (store->refQueuePendingForTest(ns) < 2)
        std::this_thread::yield();
    cv.notify_all();
    t_first.join();
    t_second.join();
    store->setRefPreCarveHookForTest(nullptr);
    return backend->putTotal() - put_before;
}

}

/// An owner move names two refs, so it must not serialize unrelated refs: two moves on disjoint
/// name pairs share one `_log` object.
TEST(CASRefWriterAppendLane, TwoMovesOnDisjointRefsCoBatch)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/move_cobatch"};
    const ManifestId id_a = publishEmptyPart(store, ns, "a");
    const ManifestId id_c = publishEmptyPart(store, ns, "c");

    const uint64_t puts = logObjectsForTwoQueuedMutations(store, backend, ns,
        [&]
        {
            store->appendRefOps(ns, MutationScope::refs("a", "b"),
                [&](const RefTableState &) { return ownerMoveOps("a", "b", id_a.ref); },
                RootMutationOrigin::Writer, RootMutationKind::Move);
        },
        [&]
        {
            store->appendRefOps(ns, MutationScope::refs("c", "d"),
                [&](const RefTableState &) { return ownerMoveOps("c", "d", id_c.ref); },
                RootMutationOrigin::Writer, RootMutationKind::Move);
        });

    EXPECT_EQ(puts, 1u) << "moves on disjoint refs must flush as one log";
    EXPECT_FALSE(store->resolveRef(ns, "a").has_value());
    EXPECT_FALSE(store->resolveRef(ns, "c").has_value());
    EXPECT_TRUE(store->resolveRef(ns, "b").has_value());
    EXPECT_TRUE(store->resolveRef(ns, "d").has_value());
}

/// A move and a mutation of the move's destination name touch the same ref, so they must not share a
/// batch: the second would be validated against a state that does not yet contain the first.
TEST(CASRefWriterAppendLane, MoveAndRefOpOnSameNameDoNotCoBatch)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/move_samename"};
    const ManifestId id_a = publishEmptyPart(store, ns, "a");

    const uint64_t puts = logObjectsForTwoQueuedMutations(store, backend, ns,
        [&]
        {
            store->appendRefOps(ns, MutationScope::refs("a", "b"),
                [&](const RefTableState &) { return ownerMoveOps("a", "b", id_a.ref); },
                RootMutationOrigin::Writer, RootMutationKind::Move);
        },
        [&]
        {
            store->appendRefOps(ns, MutationScope::ref("b"),
                [&](const RefTableState &) { return precommitPairOps("b", 900000010); },
                RootMutationOrigin::Writer, RootMutationKind::Publish);
        });

    EXPECT_EQ(puts, 2u) << "a move and a mutation of its destination must flush as two logs";
}

/// ===================================================================================
/// rev.6 Task 8: the recovery seal (spec §recovery-seal / §seal-id / §seal-soundness). At an UNCLEAN
/// mount, `ensureRefTableRecovered` must close every dead epoch it discovers with an immediate
/// snapshot -- published at the UPPER BOUND of the dead-epoch region, `{liveWriterEpoch() - 1,
/// UINT64_MAX}` -- BEFORE the table is exposed as recovered, so no late predecessor PUT from any dead
/// epoch can ever surface to a cold fold or a fresh recovery.
/// ===================================================================================

namespace
{

/// Seeds crash-style predecessor debris for the seal tests: two DEAD epochs (1 and 2) of durable logs
/// under `ns` -- epoch 1 births ref "a", epoch 2 adds ref "b" -- with no snapshot, and burns the
/// durable epoch counter to exactly 2 so a subsequent `Pool::open` allocates epoch 3 (both dead
/// epochs land strictly below the fresh writer's own, as `dead_region_nonempty` requires).
void seedSealFixtureDeadEpochs(const BackendPtr & backend, const Layout & layout, const RootNamespace & ns)
{
    allocateWriterEpochForTest(backend, layout, "test");   /// burns epoch 1
    allocateWriterEpochForTest(backend, layout, "test");   /// burns epoch 2

    RefLogTxn birth;
    birth.ns = ns.string();
    birth.txn_id = RefTxnId{1, 1};
    birth.ops = {namespaceBirthOp(), publishCommittedOps("a", manifestRef(1, 1, 1))[0],
                 publishCommittedOps("a", manifestRef(1, 1, 1))[1]};
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, birth);

    /// Epoch 2 opened the namespace with its tombstone at `{1,2}` and wrote `{2,1}`; it ended uncleanly,
    /// so the recovering mount of epoch 3 must close epoch 2 at `{2,2}`.
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, DB::Cas::tests::tombstoneTxn(ns.string(), RefTxnId{1, 2}, 2));
    RefLogTxn mut;
    mut.ns = ns.string();
    mut.txn_id = RefTxnId{2, 1};
    mut.prev_epoch_seal = RefTxnId{1, 2};
    mut.ops = {publishCommittedOps("b", manifestRef(2, 1, 1))[0],
               publishCommittedOps("b", manifestRef(2, 1, 1))[1]};
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, mut);
    /// Epoch 2 wrote under the generation 3 rule, so `_ckpt` is the generation 3 body creation left.
    const NamespaceLifeId life = lifeIfCatalogedForTest(backend, layout, ns).value();
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = std::nullopt,
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt,
    }, 3)));
}

/// Plants a same-uuid, UNCLEAN (crash-style, no farewell) predecessor mount lease at `epoch`: a bare
/// `claimMount` followed by a GC fence-out -- mirrors `CASMountOpenWaits.FencedPriorReclaimsWithoutAnyWait`. A fenced
/// prior is an immediate certificate of death (`claimMountAwaitingExpiry` reclaims it on its FIRST
/// attempt, no observation polling), so a fake-clocked successor `Pool::open` above it becomes
/// unclean deterministically, without any real sleep.
void seedUncleanPredecessorMount(const BackendPtr & backend, const Layout & layout, uint64_t epoch)
{
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    claimMount(op, layout, "test", UInt128(1), epoch, /*now_ms=*/1000, /*ttl_ms=*/500);
    fenceOutRefMount(*backend, layout.mountKey("test"));
}

/// The budget every seal test's successor `Pool::open` uses: a 500ms lease TTL needs a scaled-down
/// budget (RFC cas-s3-timeout-retry-control §required-timeout-model: attempt_timeout + safety_margin <
/// lease TTL) -- mirrors `CASMountOpenWaits.FencedPriorReclaimsWithoutAnyWait` exactly.
CasRequestBudget sealTestTinyBudget()
{
    return CasRequestBudget{.attempt_timeout_ms = 50, .lease_safety_margin_ms = 50, .connect_timeout_cap_ms = std::nullopt};
}

}

/// The `RefWriterRecoverySeal` suite is RETIRED with the sentinel seal it pinned, and the replacement is
/// `gtest_cas_ref_recovery_cas_walk.cpp` (`CASRefRecoveryCasWalk`), which covers the same duties against
/// the in-band mechanism: a dead epoch closed at `{E, T+1}`, a concurrent recoverer's seal adopted, a
/// straggler adopted and re-sealed at the new `T+1`, chained seals across burned epochs, and genesis.
///
/// Three of its properties changed MEANING rather than mechanism, and a reader looking for them here
/// should know where they went:
///
///   - "a clean boundary does not seal" is GONE as a rule. Sealing is now decided by `epoch < live_epoch`
///     alone, never by how the predecessor died: the seal is the chain link that makes a MISSING epoch
///     detectable, and a chain with holes in it wherever a mount shut down cleanly is not a chain.
///   - "a late log below the seal is invisible to recovery" is replaced by something stronger, and the
///     replacement is what makes the detector unnecessary: the seal occupies the ghost's own log key, so
///     a late PUT is REFUSED by the store instead of landing somewhere a reader must learn to ignore.
///   - the `sealed_from` inventory assertions are gone with the field; the chain link recovery installs
///     is `last_epoch_seal`, asserted in the new suite and in `CASRecoveryStreaming`'s inventory test.
///
/// The fixtures above (`seedSealFixtureDeadEpochs`, `seedUncleanPredecessorMount`, `sealTestTinyBudget`)
/// are KEPT: the recovery-retry suite below drives the same dead-epoch shape.

/// ===================================================================================
/// Layer 1 of the stuck-table-load fix: `ensureRefTableRecovered` retries a whole recovery attempt
/// after a TRANSIENT object-store NETWORK_ERROR (bounded by `kCasMaxRecoveryWalks`), instead of
/// failing the table's async load permanently. Non-transient errors and the terminal vanish-race
/// brake still fail fast.
/// ===================================================================================

TEST(CASRefWriterRecoveryRetry, TransientSealFailureIsRetriedThenSucceeds)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/retry_ok"};

    seedSealFixtureDeadEpochs(backend, layout, ns);
    seedUncleanPredecessorMount(backend, layout, /*epoch=*/2);

    uint64_t fake_now = 1'000'000;

    PoolConfig config;
    config.server_id = UInt128(1);
    config.mount_lease_ttl_ms = std::chrono::milliseconds(500);
    config.cas_request_budget = sealTestTinyBudget();
    config.cas_request_budget.recovery_retry_initial_backoff_ms = 1000;
    config.cas_request_budget.recovery_retry_max_backoff_ms = 30000;
    /// Captured by value: `fake_now` stays frozen for the whole test (see below), and the Pool can
    /// outlive this stack frame (a background publish holds `shared_from_this()`), so a by-reference
    /// capture would dangle.
    config.boot_ms_fn = [fake_now] { return fake_now; };
    config.wait_sleep_fn = [](uint64_t) {};
    auto store = openPoolWithConfig(backend, config);
    ASSERT_TRUE(store);
    ASSERT_EQ(store->liveWriterEpoch(), 3u);

    /// The engine's own clock advances (its sleep is what moves it), while `fake_now` -- the FENCE's
    /// clock -- stays frozen, which is what keeps the mount alive across a retry: advancing it past the
    /// tiny lease TTL would drop the fence and abort recovery, exercising the fence path instead.
    VirtualRetryClock::installOn(store);

    /// Fail the epoch seal's conditional create for the whole of ONE recovery attempt, then clear the
    /// fault from the recovery retry seam -- the only point between two recovery attempts a test can
    /// reach. A bounded fault count cannot express this: the write engine reissues within a call, so a
    /// count of two is spent by that one call's own reissues and no recovery retry ever happens. The
    /// seal is a LOG transaction at `{2,2}` -- the slot after the dead epoch's last durable id --
    /// because INV-2 closes an epoch in-band, at the key a straggler would have taken.
    const RefTxnId seal_id{2, 2};
    backend->fault_key_substr = layout.refLogKey(DB::Cas::tests::fixture::fixtureLife(ns), seal_id);
    backend->fault_latched = true;
    store->setRefRecoveryRetrySleepForTest([&backend](uint64_t, const auto &) { backend->disarmFaults(); });

    using ProfileEvents::global_counters;
    const auto retries_before = global_counters[ProfileEvents::CASRefRecoveryRetries];
    const auto sealed_before = global_counters[ProfileEvents::CASRefRecoveryEpochSealed];

    EXPECT_EQ(store->listRefs(ns).size(), 2u) << "recovery must succeed after retrying past the fault";

    EXPECT_EQ(global_counters[ProfileEvents::CASRefRecoveryRetries], retries_before + 1);
    /// One tombstone closes the chain, minted by the retried attempt.
    EXPECT_EQ(global_counters[ProfileEvents::CASRefRecoveryEpochSealed], sealed_before + 1);
}

TEST(CASRefWriterRecoveryRetry, RecoveryDoesNotEnumerateItsStream)
{
    /// A recovery stream LIST used to be a transient failure leg. The checkpoint now names both the
    /// base and frontier, so the same injected failures must remain untouched while recovery seals.
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/retry_list"};

    seedSealFixtureDeadEpochs(backend, layout, ns);
    seedUncleanPredecessorMount(backend, layout, /*epoch=*/2);

    uint64_t fake_now = 1'000'000;

    PoolConfig config;
    config.server_id = UInt128(1);
    config.mount_lease_ttl_ms = std::chrono::milliseconds(500);
    config.cas_request_budget = sealTestTinyBudget();
    /// Captured by value: `fake_now` is never mutated in this test, and the Pool can outlive this
    /// stack frame (a background publish holds `shared_from_this()`), so a by-reference capture would
    /// dangle.
    config.boot_ms_fn = [fake_now] { return fake_now; };
    config.wait_sleep_fn = [](uint64_t) {};
    auto store = openPoolWithConfig(backend, config);
    ASSERT_TRUE(store);
    ASSERT_EQ(store->liveWriterEpoch(), 3u);

    store->setCasRetrySleepForTest([](uint64_t) {});

    /// If recovery ever reintroduces a stream LIST, this injection turns the attempt into a retry and
    /// consumes the counter. `namespaceFilesLifeIfReadable` reaches writer recovery without performing
    /// the unrelated user-facing `listRefs` enumeration.
    backend->list_fault_count = 2;

    using ProfileEvents::global_counters;
    const auto retries_before = global_counters[ProfileEvents::CASRefRecoveryRetries];
    const auto sealed_before = global_counters[ProfileEvents::CASRefRecoveryEpochSealed];

    ASSERT_TRUE(store->namespaceFilesLifeIfReadable(ns));
    EXPECT_EQ(backend->list_fault_count, 2);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefRecoveryRetries], retries_before);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefRecoveryEpochSealed], sealed_before + 1)
        << "the chain is closed by one tombstone without enumerating the stream";
}

/// A transient failure that never clears ends recovery after `kCasMaxRecoveryWalks` walks, however much
/// time the pauses take: seven 60 s pauses pass and no elapsed-time check ends the loop.
TEST(CASRefWriterRecoveryRetry, TransientFailureThatNeverClearsPropagatesAfterTheWalkCap)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/retry_cap"};

    seedSealFixtureDeadEpochs(backend, layout, ns);
    seedUncleanPredecessorMount(backend, layout, /*epoch=*/2);

    /// Held in a shared atomic, not a plain local: this test mutates the clock via the retry-sleep
    /// hook below, and the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto fake_now = std::make_shared<std::atomic<uint64_t>>(1'000'000);

    PoolConfig config;
    config.server_id = UInt128(1);
    /// Lease TTL far above the total pause time, so the fence never ends the loop before the cap does.
    config.mount_lease_ttl_ms = std::chrono::milliseconds(3'600'000);
    config.cas_request_budget = sealTestTinyBudget();
    config.cas_request_budget.recovery_retry_initial_backoff_ms = 60'000;
    config.cas_request_budget.recovery_retry_max_backoff_ms = 60'000;
    config.boot_ms_fn = [fake_now] { return fake_now->load(); };
    config.wait_sleep_fn = [](uint64_t) {};
    auto store = openPoolWithConfig(backend, config);
    ASSERT_TRUE(store);
    store->setCasRetrySleepForTest([fake_now](uint64_t ms) { *fake_now += ms; });

    /// The tombstone at `{2,2}`, the slot after the chain's last record, is the first log the walk writes.
    const RefTxnId seal_id{2, 2};
    backend->fault_key_substr = layout.refLogKey(DB::Cas::tests::fixture::fixtureLife(ns), seal_id);
    backend->fault_latched = true;

    using ProfileEvents::global_counters;
    const auto retries_before = global_counters[ProfileEvents::CASRefRecoveryRetries];
    const uint64_t clock_before = fake_now->load();
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { store->listRefs(ns); });

    EXPECT_EQ(global_counters[ProfileEvents::CASRefRecoveryRetries], retries_before + (kCasMaxRecoveryWalks - 1))
        << "eight walks mean seven pauses";
    EXPECT_GE(fake_now->load() - clock_before, uint64_t{7} * 60'000) << "420 s of pauses passed, so no elapsed-time check ended the loop";
}

TEST(CASRefWriterRecoveryRetry, NonNetworkErrorIsNotRetried)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/retry_fatal"};

    seedSealFixtureDeadEpochs(backend, layout, ns);
    seedUncleanPredecessorMount(backend, layout, /*epoch=*/2);

    PoolConfig config;
    config.server_id = UInt128(1);
    config.mount_lease_ttl_ms = std::chrono::milliseconds(500);
    config.cas_request_budget = sealTestTinyBudget();
    config.wait_sleep_fn = [](uint64_t) {};
    auto store = openPoolWithConfig(backend, config);
    ASSERT_TRUE(store);

    /// Owned by the closure: the pool may outlive this frame and retry a farewell request.
    auto sleep_calls = std::make_shared<std::atomic<size_t>>(0);
    store->setCasRetrySleepForTest([sleep_calls](uint64_t) { ++*sleep_calls; });

    /// A foreign writer lands DIFFERENT valid bytes at the seal key; resolve-before-reissue then throws
    /// CORRUPTED_DATA (a real cross-process seal conflict), which must NOT be retried.
    const RefTxnId seal_id{2, 2};
    backend->corrupt_key_substr = layout.refLogKey(DB::Cas::tests::fixture::fixtureLife(ns), seal_id);
    backend->corrupt_count = 1;

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->listRefs(ns); });
    EXPECT_EQ(backend->corrupt_count, 0)
        << "the test must reach the injected foreign seal conflict, not fail on fixture validation";
    EXPECT_EQ(sleep_calls->load(), 0u) << "a non-transient error must fail fast with zero backoff sleeps";
}

TEST(CASRefWriterRecoveryRetry, VanishBrakeStaysTerminalNotRetried)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/retry_vanish"};
    const ManifestRef ma = manifestRef(1, 1, 1);

    /// Stage B (Task 4-C): pin `ns` to the sentinel before the raw snapshot below -- `store->listRefs`
    /// further down is a real production read that would otherwise mint a fresh RANDOM incarnation for
    /// this unadmitted namespace instead of adopting the sentinel the raw fixture writes at.
    DB::Cas::tests::fixture::admitLive(*backend, layout, ns);
    const RefTxnId snap_x{1, 10};
    std::vector<RefOp> base_ops{namespaceBirthOp()};
    const auto publish_a = publishCommittedOps("a", ma);
    base_ops.insert(base_ops.end(), publish_a.begin(), publish_a.end());
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), snap_x, std::move(base_ops), std::nullopt});
    writeRefSnapshotRaw(*backend, layout, minimalLiveSnapshot(ns.string(), snap_x, {committedRow("a", ma)}));
    writeRecoverableCkptForRawFixture(*backend, layout, ns, RefCkpt{
        .life_epoch = 1,
        .committed_through = snap_x,
        .checkpoint_snapshot_id = snap_x,
        .last_epoch_seal = std::nullopt,
    });

    auto store = openPool(backend);

    /// Owned by the closure: the pool may outlive this frame and retry a farewell request.
    auto sleep_calls = std::make_shared<std::atomic<size_t>>(0);
    store->setCasRetrySleepForTest([sleep_calls](uint64_t) { ++*sleep_calls; });

    /// A checkpoint-named snapshot belongs to the caller's immutable authority cut. If that exact
    /// object is absent, recovery must report corruption immediately; it must neither reinterpret a
    /// transient disappearance as a new authority cut nor enter the outer transient-retry loop.
    const String vkey = layout.refSnapshotKey(DB::Cas::tests::fixture::fixtureLife(ns), snap_x);
    backend->vanish_once_keys.insert(vkey);

    using ProfileEvents::global_counters;
    const auto retries_before = global_counters[ProfileEvents::CASRefRecoveryRetries];

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { store->listRefs(ns); });

    EXPECT_FALSE(backend->vanish_once_keys.contains(vkey))
        << "the test must reach the checkpoint-named snapshot GET, not fail on earlier fixture validation";
    EXPECT_EQ(global_counters[ProfileEvents::CASRefRecoveryRetries], retries_before)
        << "missing immutable checkpoint authority is terminal; the outer transient-retry loop must NOT re-drive it";
    EXPECT_EQ(sleep_calls->load(), 0u) << "no backoff sleep for missing immutable checkpoint authority";
}

TEST(CASRefWriterRecoveryRetry, ThrowingBackoffSleepDoesNotWedgeRecovery)
{
    /// If the backoff sleep itself throws (e.g. a clock syscall failure), the retry loop must re-acquire
    /// state_mutex before unwinding so the SCOPE_EXIT that clears `recovery_in_progress` runs LOCKED --
    /// otherwise a later touch would hang forever on the never-cleared flag. This drives that path and
    /// then proves a second touch can still recover (the lane is not wedged).
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/retry_sleep_throw"};

    seedSealFixtureDeadEpochs(backend, layout, ns);
    seedUncleanPredecessorMount(backend, layout, /*epoch=*/2);

    PoolConfig config;
    config.server_id = UInt128(1);
    config.mount_lease_ttl_ms = std::chrono::milliseconds(500);
    config.cas_request_budget = sealTestTinyBudget();
    config.wait_sleep_fn = [](uint64_t) {};
    auto store = openPoolWithConfig(backend, config);
    ASSERT_TRUE(store);

    /// First touch: the seal create fails transiently and the next thing either loop does is sleep on
    /// this one seam -- the write engine's reissue pause is simply the first to reach it -- so the throw
    /// lands while `recovery_in_progress` is set, which is the state this test is about.
    /// Owned by the closure: the pool may outlive this frame and retry a farewell request.
    auto sleep_should_throw = std::make_shared<std::atomic<bool>>(true);
    store->setCasRetrySleepForTest([sleep_should_throw](uint64_t)
    {
        if (sleep_should_throw->load())
            throw std::runtime_error("injected backoff-sleep failure");
    });
    const RefTxnId seal_id{2, 2};
    backend->fault_key_substr = layout.refLogKey(DB::Cas::tests::fixture::fixtureLife(ns), seal_id);
    backend->fault_count = 1;

    EXPECT_ANY_THROW(store->listRefs(ns));   /// the sleep failure propagates

    /// The lane must NOT be wedged: with the fault now spent and the sleep no longer throwing, a second
    /// touch recovers cleanly. If recovery_in_progress had leaked (SCOPE_EXIT run unlocked / not run), a
    /// concurrent-safe second recovery would deadlock or mis-behave.
    sleep_should_throw->store(false);
    EXPECT_EQ(store->listRefs(ns).size(), 2u) << "a second touch must recover; the retry lane is not wedged";
}

/// ===================================================================================
/// The recovery loop ends after `kCasMaxRecoveryWalks` walks in total, whichever mix of transient
/// failures and structural restarts spent them. Pauses are no-ops, so only the cap can end the loop.
/// ===================================================================================

namespace
{

enum class WalkFate : uint8_t
{
    Succeed,
    FailTransiently,
    /// The walk ends by finding `_ckpt` replaced, which asks for a restart.
    Restart,
    Corrupt,
};

/// Decides each walk's fate from its position; a walk past the end of the script succeeds.
struct RecoveryWalkScript
{
    std::vector<WalkFate> fates;
    int transient_code = DB::ErrorCodes::S3_ERROR;
    /// Set before the recovery starts; run on the recovering thread.
    std::function<void(uint32_t walk)> before_walk;
    std::function<void()> on_pause;
    std::function<void(const String & key)> on_read;
    std::atomic<bool> armed{false};
    std::atomic<uint32_t> walks{0};
    std::atomic<uint32_t> pauses{0};
    std::atomic<uint32_t> ckpt_reads_in_walk{0};
    std::atomic<bool> replacing_ckpt{false};

    WalkFate current() const
    {
        const uint32_t n = walks.load();
        return n >= 1 && n <= fates.size() ? fates[n - 1] : WalkFate::Succeed;
    }
};

struct ScriptedRecovery
{
    std::shared_ptr<RefWriterTestBackend> backend;
    std::shared_ptr<RecoveryWalkScript> script;
    PoolPtr store;
    RootNamespace ns;
};

/// With `production_backoff_ms`, the pool keeps its own backoff and pauses that long after a failed walk.
ScriptedRecovery openScriptedRecovery(std::vector<WalkFate> fates, std::optional<uint64_t> production_backoff_ms = std::nullopt)
{
    ScriptedRecovery scripted;
    scripted.backend = std::make_shared<RefWriterTestBackend>();
    scripted.script = std::make_shared<RecoveryWalkScript>();
    scripted.script->fates = std::move(fates);
    scripted.ns = RootNamespace{"srv1/walk_cap"};
    const Layout layout("p");

    seedSealFixtureDeadEpochs(scripted.backend, layout, scripted.ns);
    seedUncleanPredecessorMount(scripted.backend, layout, /*epoch=*/2);

    PoolConfig config;
    config.server_id = UInt128(1);
    config.mount_lease_ttl_ms = std::chrono::milliseconds(500);
    config.cas_request_budget = sealTestTinyBudget();
    config.boot_ms_fn = [] { return uint64_t{1'000'000}; };
    config.wait_sleep_fn = [](uint64_t) {};
    if (production_backoff_ms)
    {
        config.cas_request_budget.recovery_retry_initial_backoff_ms = *production_backoff_ms;
        config.cas_request_budget.recovery_retry_max_backoff_ms = *production_backoff_ms;
    }
    config.recovery_pre_first_request_hook_for_test = [script = scripted.script]
    {
        if (!script->armed)
            return;
        const uint32_t walk = ++script->walks;
        script->ckpt_reads_in_walk = 0;
        if (script->before_walk)
            script->before_walk(walk);
        if (script->current() == WalkFate::FailTransiently)
            throw DB::Exception(script->transient_code, "scripted walk failure");
        if (script->current() == WalkFate::Corrupt)
            throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "scripted walk corruption");
    };
    scripted.store = openPoolWithConfig(scripted.backend, config);
    if (!production_backoff_ms)
    {
        scripted.store->setCasRetrySleepForTest([](uint64_t) {});
        scripted.store->setRefRecoveryRetrySleepForTest([script = scripted.script](uint64_t, const auto &)
        {
            ++script->pauses;
            if (script->on_pause)
                script->on_pause();
        });
    }

    /// A walk reads `_ckpt` first and last; replacing it between the two makes the last read disagree.
    const NamespaceLifeId life = lifeIfCatalogedForTest(scripted.backend, layout, scripted.ns).value();
    const String ckpt_key = layout.refCkptKey(life);
    scripted.backend->read_observer = [script = scripted.script, ckpt_key, layout, life,
                                       weak_backend = std::weak_ptr<RefWriterTestBackend>(scripted.backend)](const String & key)
    {
        if (script->armed && script->on_read)
            script->on_read(key);
        if (!script->armed || key != ckpt_key || script->replacing_ckpt)
            return;
        if (++script->ckpt_reads_in_walk != 2 || script->current() != WalkFate::Restart)
            return;
        script->replacing_ckpt = true;
        SCOPE_EXIT({ script->replacing_ckpt = false; });
        const BackendPtr backend_ptr = weak_backend.lock();
        ASSERT_TRUE(backend_ptr);
        const auto sampled = readCkptForTest(backend_ptr, layout, life);
        ASSERT_TRUE(sampled);
        ASSERT_TRUE(replaceForTest(backend_ptr, ckpt_key, encodeRefCkptAtGeneration(sampled->ckpt, 3), sampled->etag));
    };
    scripted.script->armed = true;
    return scripted;
}

}

TEST(CASRefWriterRecoveryRetry, SuccessOnTheEighthWalkInstalls)
{
    auto scripted = openScriptedRecovery(std::vector<WalkFate>(7, WalkFate::FailTransiently));

    EXPECT_EQ(scripted.store->listRefs(scripted.ns).size(), 2u);
    EXPECT_EQ(scripted.script->walks.load(), 8u);
}

TEST(CASRefWriterRecoveryRetry, ATransientFailureOnTheEighthWalkRethrows)
{
    auto scripted = openScriptedRecovery(std::vector<WalkFate>(8, WalkFate::FailTransiently));

    /// The failure of the last walk propagates unchanged, not recoded as a retry-later error.
    expectThrowsCodeWithMessage(DB::ErrorCodes::S3_ERROR, "scripted walk failure",
        [&] { scripted.store->listRefs(scripted.ns); });
    EXPECT_EQ(scripted.script->walks.load(), 8u) << "no ninth walk after the cap";
    EXPECT_EQ(scripted.script->pauses.load(), 7u) << "a pause follows every failed walk except the last";
}

TEST(CASRefWriterRecoveryRetry, AStructuralRestartOnTheEighthWalkReportsExhaustion)
{
    std::vector<WalkFate> fates(5, WalkFate::FailTransiently);
    fates.insert(fates.end(), 3, WalkFate::Restart);
    auto scripted = openScriptedRecovery(std::move(fates));

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "the last walk restarted because the checkpoint or its base moved",
        [&] { scripted.store->listRefs(scripted.ns); });
    EXPECT_EQ(scripted.script->walks.load(), 8u) << "no ninth walk after the cap";
    EXPECT_EQ(scripted.script->pauses.load(), 5u);
}

TEST(CASRefWriterRecoveryRetry, MixedFailuresEndAtEightWalks)
{
    using enum WalkFate;
    auto scripted = openScriptedRecovery({Restart, FailTransiently, Restart, Restart, FailTransiently, Restart,
                                          FailTransiently, FailTransiently});

    /// Transient failures end at walks 2, 5, 7 and 8; the last one is not followed by a pause.
    expectThrowsCodeWithMessage(DB::ErrorCodes::S3_ERROR, "scripted walk failure",
        [&] { scripted.store->listRefs(scripted.ns); });
    EXPECT_EQ(scripted.script->walks.load(), 8u) << "no ninth walk after the cap";
    EXPECT_EQ(scripted.script->pauses.load(), 3u);
}

/// The eighth walk is also the fourth restart in a row, so the structural brake reports it.
TEST(CASRefWriterRecoveryRetry, TheEighthWalkAsTheFourthConsecutiveRestartHitsTheBrake)
{
    std::vector<WalkFate> fates(4, WalkFate::FailTransiently);
    fates.insert(fates.end(), 4, WalkFate::Restart);
    auto scripted = openScriptedRecovery(std::move(fates));

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "restarted 3 times",
        [&] { scripted.store->listRefs(scripted.ns); });
    EXPECT_EQ(scripted.script->walks.load(), 8u);
}

/// Guard: restarts alone stop at the structural brake (the initial walk plus three restarts), well
/// before the cap.
TEST(CASRefWriterRecoveryRetry, TheStructuralBrakeEndsBeforeEightWalks)
{
    auto scripted = openScriptedRecovery(std::vector<WalkFate>(20, WalkFate::Restart));

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "restarted 3 times",
        [&] { scripted.store->listRefs(scripted.ns); });
    EXPECT_EQ(scripted.script->walks.load(), 4u);
}

/// ===================================================================================
/// A stopped owner: no new walk after a failed walk; a restart after a successful walk, a structural exit
/// and a follower keep their plain answers.
/// ===================================================================================

namespace
{

std::exception_ptr queryTimeout()
{
    return std::make_exception_ptr(DB::Exception(DB::ErrorCodes::TIMEOUT_EXCEEDED, "test: the query timed out"));
}

}

TEST(CASRefWriterRecoveryRetry, OwnerTimeoutEndsAfterFailedWalkTransportTimeoutCanRecover)
{
    {
        SCOPED_TRACE("the owner timed out during a failed walk");
        auto scripted = openScriptedRecovery({WalkFate::FailTransiently});
        onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
        {
            scripted.script->before_walk = [&query](uint32_t) { query.kill(queryTimeout()); };
            expectThrowsCodeWithMessage(DB::ErrorCodes::S3_ERROR, "scripted walk failure",
                [&] { scripted.store->listRefs(scripted.ns); });
            scripted.script->before_walk = {};
        });
        EXPECT_EQ(scripted.script->walks.load(), 1u) << "no walk after the owner's timeout";
        EXPECT_EQ(scripted.script->pauses.load(), 0u);
    }
    {
        SCOPED_TRACE("control: a transport timeout under a live owner");
        auto scripted = openScriptedRecovery({WalkFate::FailTransiently});
        scripted.script->transient_code = DB::ErrorCodes::TIMEOUT_EXCEEDED;
        onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery &)
        {
            size_t refs = 0;
            EXPECT_NO_THROW(refs = scripted.store->listRefs(scripted.ns).size());
            EXPECT_EQ(refs, 2u);
        });
        EXPECT_EQ(scripted.script->walks.load(), 2u);
    }
}

TEST(CASRefWriterRecoveryRetry, StopAfterTransientFailureStartsNoNewWalk)
{
    for (const bool stop_in_backoff : {false, true})
    {
        SCOPED_TRACE(stop_in_backoff ? "stop in the backoff" : "stop during the failed walk");
        auto scripted = openScriptedRecovery({WalkFate::FailTransiently});
        onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
        {
            if (stop_in_backoff)
                scripted.script->on_pause = [&query] { query.kill(); };
            else
                scripted.script->before_walk = [&query](uint32_t) { query.kill(); };
            expectThrowsCodeWithMessage(DB::ErrorCodes::S3_ERROR, "scripted walk failure",
                [&] { scripted.store->listRefs(scripted.ns); });
            scripted.script->on_pause = {};
            scripted.script->before_walk = {};
        });
        EXPECT_EQ(scripted.script->walks.load(), 1u);
        EXPECT_EQ(scripted.script->pauses.load(), stop_in_backoff ? 1u : 0u);
    }
}

/// The pool's own backoff, ten seconds long, sleeps in owner-stop slices: a kill during a slice ends recovery when that
/// slice ends, with no further slice and no new walk.
TEST(CASRefWriterRecoveryRetry, StopDuringBackoffEndsWithinASlice)
{
    auto scripted = openScriptedRecovery({WalkFate::FailTransiently}, /*production_backoff_ms=*/10'000);
    std::mutex mutex;
    std::condition_variable cv;
    bool sleeping = false;
    bool killed = false;
    std::vector<uint64_t> slices;
    scripted.store->setRefRecoveryRetrySliceSleepForTest([&](uint64_t ms)
    {
        std::unique_lock lock(mutex);
        slices.push_back(ms);
        sleeping = true;
        cv.notify_all();
        cv.wait_for(lock, STOP_WATCHDOG, [&] { return killed; });
    });
    onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
    {
        std::thread killer([&]
        {
            std::unique_lock lock(mutex);
            cv.wait_for(lock, STOP_WATCHDOG, [&] { return sleeping; });
            query.kill();
            killed = true;
            cv.notify_all();
        });
        expectThrowsCodeWithMessage(DB::ErrorCodes::S3_ERROR, "scripted walk failure",
            [&] { scripted.store->listRefs(scripted.ns); });
        killer.join();
    });
    ASSERT_EQ(slices.size(), 1u) << "a slice started after the kill";
    EXPECT_EQ(*std::max_element(slices.begin(), slices.end()), static_cast<uint64_t>(DB::Cas::kOwnerStopSlice.count()))
        << "the backoff is not sliced at the owner-stop slice";
    EXPECT_EQ(scripted.script->walks.load(), 1u);
}

TEST(CASRefWriterRecoveryRetry, StopDuringCorruptionConfirmationIsNotCorruption)
{
    auto scripted = openScriptedRecovery({WalkFate::Corrupt});
    const String catalog_key = scripted.store->layout().refCatalogKey();
    /// The walk fails before its first request, so the next catalog read is the confirmation's.
    std::atomic<bool> walk_failed{false};
    std::atomic<bool> confirmation_read_lost{false};
    onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
    {
        scripted.script->before_walk = [&](uint32_t) { walk_failed = true; };
        scripted.script->on_read = [&](const String & key)
        {
            if (key != catalog_key || !walk_failed.exchange(false))
                return;
            confirmation_read_lost = true;
            query.kill();
            throw Poco::TimeoutException("test: the confirmation's catalog read is lost");
        };
        String error;
        try
        {
            scripted.store->listRefs(scripted.ns);
        }
        catch (const Poco::TimeoutException & e)
        {
            error = e.message();
        }
        catch (...)
        {
            error = "unexpected: " + DB::getCurrentExceptionMessage(false);
        }
        EXPECT_EQ(error, "test: the confirmation's catalog read is lost") << "the confirmation's own failure";
        scripted.script->before_walk = {};
        scripted.script->on_read = {};
    });
    EXPECT_TRUE(confirmation_read_lost.load()) << "the owner stopped during the corruption confirmation";
    EXPECT_EQ(scripted.script->walks.load(), 1u);

    /// The failure released the recovery and `state_mutex`, so the next recovery of the table proceeds. A wedged one
    /// keeps its own references to the pool, so its thread is left behind.
    auto next_recovery = std::make_shared<std::promise<size_t>>();
    auto recovered = next_recovery->get_future();
    std::thread next([store = scripted.store, ns = scripted.ns, next_recovery]
    {
        try
        {
            next_recovery->set_value(store->listRefs(ns).size());
        }
        catch (...)
        {
            next_recovery->set_exception(std::current_exception());
        }
    });
    if (recovered.wait_for(STOP_WATCHDOG) != std::future_status::ready)
    {
        next.detach();
        FAIL() << "the next recovery of the table did not return";
    }
    next.join();
    EXPECT_EQ(recovered.get(), 2u);
    EXPECT_EQ(scripted.script->walks.load(), 2u);
}

/// A confirmation that fails under a live owner did not establish that the catalog still names the life, so its own
/// failure is the answer, never the walk's corruption.
TEST(CASRefWriterRecoveryRetry, FailedCorruptionConfirmationUnderALiveOwnerIsNotCorruption)
{
    auto scripted = openScriptedRecovery({WalkFate::Corrupt});
    const String catalog_key = scripted.store->layout().refCatalogKey();
    /// The walk fails before its first request, so the next catalog read is the confirmation's.
    std::atomic<bool> walk_failed{false};
    std::atomic<bool> confirmation_read_refused{false};
    int code = 0;
    String message;
    onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery &)
    {
        scripted.script->before_walk = [&](uint32_t) { walk_failed = true; };
        scripted.script->on_read = [&](const String & key)
        {
            if (key != catalog_key || !walk_failed.exchange(false))
                return;
            confirmation_read_refused = true;
            throw DB::Exception(DB::ErrorCodes::READONLY, "test: the confirmation's catalog read is refused");
        };
        try
        {
            scripted.store->listRefs(scripted.ns);
        }
        catch (const DB::Exception & e)
        {
            code = e.code();
            message = e.message();
        }
        scripted.script->before_walk = {};
        scripted.script->on_read = {};
    });
    EXPECT_TRUE(confirmation_read_refused.load());
    EXPECT_EQ(code, DB::ErrorCodes::READONLY) << message;
    EXPECT_NE(message.find("the confirmation's catalog read is refused"), String::npos) << message;
    EXPECT_EQ(scripted.script->walks.load(), 1u);
}

/// A kill in the backoff after a network failure vetoes the next walk and keeps the network error, which the part
/// loader's classifier reads as retryable rather than as damage.
TEST(CASRefWriterRecoveryRetry, KillInBackoffAfterNetworkFailureKeepsTheNetworkError)
{
    auto scripted = openScriptedRecovery({WalkFate::FailTransiently});
    scripted.script->transient_code = DB::ErrorCodes::NETWORK_ERROR;
    std::exception_ptr error;
    onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
    {
        scripted.script->on_pause = [&query] { query.kill(); };
        try
        {
            scripted.store->listRefs(scripted.ns);
        }
        catch (...)
        {
            error = std::current_exception();
        }
        scripted.script->on_pause = {};
    });
    ASSERT_TRUE(error);
    EXPECT_EQ(DB::getExceptionMessage(error, false).find("scripted walk failure") != String::npos, true)
        << DB::getExceptionMessage(error, false);
    EXPECT_TRUE(DB::isRetryableException(error)) << "a vetoed retry must not read as part damage";
    EXPECT_EQ(scripted.script->walks.load(), 1u);
    EXPECT_EQ(scripted.script->pauses.load(), 1u);
}

/// A walk that fails with real corruption of a life the catalog no longer names ends the same for a killed query as
/// for a live one: the confirmation is no retry, so it runs and finds the life removed.
TEST(CASRefWriterRecoveryRetry, KilledQuerysCorruptionOfARemovedLifeIsConfirmed)
{
    const auto run = [](bool kill)
    {
        auto scripted = openScriptedRecovery({WalkFate::Corrupt});
        const Layout layout("p");
        const NamespaceLifeId life = lifeIfCatalogedForTest(scripted.backend, layout, scripted.ns).value();
        std::pair<int, String> outcome{0, ""};
        onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
        {
            scripted.script->before_walk = [&](uint32_t)
            {
                eraseLifeForTest(scripted.backend, layout, life);
                if (kill)
                    query.kill();
            };
            try
            {
                outcome.second = std::to_string(scripted.store->listRefs(scripted.ns).size());
            }
            catch (const DB::Exception & e)
            {
                outcome = {e.code(), e.message()};
            }
            scripted.script->before_walk = {};
        });
        EXPECT_EQ(scripted.script->walks.load(), 1u);
        return outcome;
    };
    const auto live = run(false);
    const auto killed = run(true);
    EXPECT_NE(live.first, DB::ErrorCodes::CORRUPTED_DATA) << live.second;
    EXPECT_EQ(killed.first, live.first) << killed.second;
    EXPECT_EQ(killed.second, live.second);
}

/// A query's stored cause with the `CORRUPTED_DATA` code says nothing about the checkpoint: the failed base read
/// starts no checkpoint reread and no restart, and the stored cause propagates.
TEST(CASRefWriterRecoveryRetry, StoredCorruptedDataStartsNoCheckpointReread)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const RootNamespace ns{"srv1/stored_corruption"};
    const ManifestRef ma = manifestRef(1, 1, 1);
    DB::Cas::tests::fixture::admitLive(*backend, layout, ns);
    const NamespaceLifeId life = *lifeIfCatalogedForTest(backend, layout, ns);
    const RefTxnId snap{1, 10};
    DB::Cas::tests::fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
        .ns = ns.string(),
        .txn_id = snap,
        .ops = publishCommittedOps("a", ma),
        .prev_epoch_seal = std::nullopt});
    writeRefSnapshotRaw(*backend, layout, minimalLiveSnapshot(ns.string(), snap, {committedRow("a", ma)}));
    ASSERT_TRUE(createRaw(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = snap,
        .checkpoint_snapshot_id = snap,
        .last_epoch_seal = std::nullopt}, 1)));
    auto store = openPool(backend);
    const String snapshot_key = layout.refSnapshotKey(life, snap);
    const String ckpt_key = layout.refCkptKey(life);
    uint64_t ckpt_reads_before = 0;
    std::exception_ptr error;
    onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
    {
        /// The store fails the base read the way the S3 client does for a killed query: with the query's cause.
        backend->read_observer = [&](const String & key)
        {
            if (key != snapshot_key)
                return;
            query.kill(std::make_exception_ptr(DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "the query's stored cause")));
            DB::CurrentThread::checkIfNotCancelled();
        };
        ckpt_reads_before = backend->getCount(ckpt_key);
        try
        {
            (void)store->resolveRef(ns, "a");
        }
        catch (...)
        {
            error = std::current_exception();
        }
        backend->read_observer = {};
    });
    ASSERT_TRUE(error);
    EXPECT_NE(DB::getExceptionMessage(error, false).find("the query's stored cause"), String::npos)
        << DB::getExceptionMessage(error, false);
    EXPECT_EQ(backend->getCount(ckpt_key) - ckpt_reads_before, 1u) << "the walk's own checkpoint read, no reread";
    EXPECT_EQ(store->refRecoveryRestartsForTest(ns), 0u);
}

/// Guard: a follower waits read-only, so a killed follower takes the leader's successful recovery.
TEST(CASRefWriterRecoveryRetry, KilledFollowerConsumesSuccessfulRecovery)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    const Layout layout("p");
    const NamespaceLifeId life = seedRecoverablePart(backend, layout, RootNamespace{"srv1/killed_follower"});
    const auto park = std::make_shared<ParkedRecovery>();
    auto store = openPoolWithConfig(backend, ParkedRecovery::config(park));
    const uint64_t installs_before = store->recoveryInstallCountForTest();

    std::atomic<int> calls{0};
    auto [leader, follower] = runWithAWaiter(park, store, life.ns,
        [&]() -> std::optional<Resolved>
        {
            if (calls.fetch_add(1) == 0)
                return store->resolveRef(life.ns, "part_1");
            std::optional<DB::ThreadStatus> thread_status;
            thread_status.emplace();
            DB::Cas::tests::CasKillableQuery query(getContext().context);
            query.kill();
            return store->resolveRef(life.ns, "part_1");
        },
        [] {});
    EXPECT_TRUE(leader.get().has_value());
    std::optional<Resolved> follower_answer;
    EXPECT_NO_THROW(follower_answer = follower.get());
    EXPECT_TRUE(follower_answer.has_value());
    EXPECT_EQ(store->recoveryInstallCountForTest(), installs_before + 1) << "the follower ran no walk of its own";
}

/// Guard: a walk that succeeds but finds the checkpoint moved restarts for a stopped reader too.
TEST(CASRefWriterRecoveryRetry, CheckpointMovedRestartRunsForStoppedReader)
{
    auto scripted = openScriptedRecovery({WalkFate::Restart});
    onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
    {
        query.kill();
        size_t refs = 0;
        EXPECT_NO_THROW(refs = scripted.store->listRefs(scripted.ns).size());
        EXPECT_EQ(refs, 2u);
    });
    EXPECT_EQ(scripted.script->walks.load(), 2u) << "the restart walk ran";
    EXPECT_TRUE(scripted.store->refTableRecoveredForTest(scripted.ns));
}

/// Guard: the structural brake and the walk cap answer a stopped reader with their retryable error.
TEST(CASRefWriterRecoveryRetry, StoppedReaderAtStructuralBrakeAndWalkCapGets210)
{
    {
        SCOPED_TRACE("the structural brake");
        auto scripted = openScriptedRecovery(std::vector<WalkFate>(20, WalkFate::Restart));
        onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
        {
            query.kill();
            expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "restarted 3 times",
                [&] { scripted.store->listRefs(scripted.ns); });
        });
        EXPECT_EQ(scripted.script->walks.load(), 4u);
    }
    {
        SCOPED_TRACE("the walk cap");
        std::vector<WalkFate> fates(5, WalkFate::FailTransiently);
        fates.insert(fates.end(), 3, WalkFate::Restart);
        auto scripted = openScriptedRecovery(std::move(fates));
        onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
        {
            /// The owner stops once the failed walks are behind it: walks 6 to 8 follow successful walks.
            scripted.script->before_walk = [&query](uint32_t walk)
            {
                if (walk == 6)
                    query.kill();
            };
            expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "the last walk restarted because the checkpoint or its base moved",
                [&] { scripted.store->listRefs(scripted.ns); });
            scripted.script->before_walk = {};
        });
        EXPECT_EQ(scripted.script->walks.load(), 8u);
    }
}

/// ===================================================================================
/// Task 16: `hasAnyRefWithPrefix` -- pure existence probe, same recovery preamble as `listRefs` but
/// without materializing the full ref map (an early-exit scan).
/// ===================================================================================

TEST(CASRefWriterListRefs, HasAnyRefWithPrefixMatchesListRefsEmptiness)
{
    auto backend = std::make_shared<RefWriterTestBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/prefix_probe"};
    const RootNamespace empty_ns{"srv1/prefix_probe_empty"};

    EXPECT_FALSE(store->hasAnyRefWithPrefix(empty_ns, "")) << "a never-touched namespace has no refs";

    publishEmptyPart(store, ns, "all_1_1_0");
    publishEmptyPart(store, ns, "detached-x");

    EXPECT_TRUE(store->hasAnyRefWithPrefix(ns, "")) << "empty prefix means \"any ref at all\"";
    EXPECT_TRUE(store->hasAnyRefWithPrefix(ns, "detached-"));
    EXPECT_FALSE(store->hasAnyRefWithPrefix(ns, "moving-")) << "no ref carries this prefix";

    store->dropNamespace(ns);
    EXPECT_FALSE(store->hasAnyRefWithPrefix(ns, "")) << "a tombstoned namespace has no committed refs";
}
