#include <gtest/gtest.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasInspect.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInstrumentedBackend.h>
#include <Common/ProfileEvents.h>
#include <Poco/Exception.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace ProfileEvents
{
extern const Event CASGCRetiredCondemned;
extern const Event CASGCRetireReplaced;
extern const Event CASMountRenewalAttempts;
extern const Event CASMountRenewalRetries;
extern const Event CASMountRenewalResolved;
extern const Event CASMountRenewalRecovered;
extern const Event CASMountRenewalDeadlineExceeded;
extern const Event CASBlobIntentGet;
extern const Event CASBlobIntentPut;
extern const Event CASBlobIntentDelete;
extern const Event CASBlobIntentList;
extern const Event CASBlobGet;
extern const Event CASBlobPut;
extern const Event CASBlobDelete;
extern const Event CASBlobList;
extern const Event CASOtherPutDeduplicated;
}

using namespace DB::Cas;
using DB::Cas::tests::idOf;
using DB::Cas::tests::u128Of;
using DB::Cas::tests::currentRetiredSet;

namespace
{

PoolPtr openPool(std::shared_ptr<InMemoryBackend> & b)
{
    b = std::make_shared<InMemoryBackend>();
    return Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
}

class RenewalCounterBackend final : public InMemoryBackend
{
public:
    enum class Fault : uint8_t
    {
        None,
        ThrowBefore,
        LandThenThrow,
    };

    Fault fault = Fault::None;

    /// The fault sits on the WRITE PRIMITIVE, and only on a CONDITIONAL one: the renewal issues
    /// `op.replace`, which reaches the store here, and a create on the same key must not consume the
    /// one-shot fault.
    std::expected<String, RawConflict> write(
        const String & key,
        const String & bytes,
        const std::optional<String> & expected_value,
        TransportAccess & access) override
    {
        if (!expected_value)
            return InMemoryBackend::write(key, bytes, expected_value, access);

        const Fault current = std::exchange(fault, Fault::None);
        if (current == Fault::ThrowBefore)
            throw Poco::TimeoutException("injected renewal timeout before commit");

        auto result = InMemoryBackend::write(key, bytes, expected_value, access);
        if (current == Fault::LandThenThrow)
            throw Poco::TimeoutException("injected renewal response loss after commit");
        return result;
    }
};

CasRequestBudget renewalCounterBudget(uint32_t /*max_attempts*/ = 2)
{
    return CasRequestBudget{
        .attempt_timeout_ms = 10,
        .lease_safety_margin_ms = 20,
        .connect_timeout_cap_ms = std::nullopt,
    };
}

struct RenewalCounterSnapshot
{
    uint64_t attempts;
    uint64_t retries;
    uint64_t resolved;
    uint64_t recovered;
    uint64_t deadline_exceeded;
};

RenewalCounterSnapshot renewalCounters()
{
    using ProfileEvents::global_counters;
    return {
        .attempts = global_counters[ProfileEvents::CASMountRenewalAttempts],
        .retries = global_counters[ProfileEvents::CASMountRenewalRetries],
        .resolved = global_counters[ProfileEvents::CASMountRenewalResolved],
        .recovered = global_counters[ProfileEvents::CASMountRenewalRecovered],
        .deadline_exceeded = global_counters[ProfileEvents::CASMountRenewalDeadlineExceeded],
    };
}

void expectRenewalCounterDelta(
    const RenewalCounterSnapshot & before,
    const RenewalCounterSnapshot & after,
    uint64_t attempts,
    uint64_t retries,
    uint64_t resolved,
    uint64_t recovered,
    uint64_t deadline_exceeded)
{
    EXPECT_EQ(after.attempts - before.attempts, attempts);
    EXPECT_EQ(after.retries - before.retries, retries);
    EXPECT_EQ(after.resolved - before.resolved, resolved);
    EXPECT_EQ(after.recovered - before.recovered, recovered);
    EXPECT_EQ(after.deadline_exceeded - before.deadline_exceeded, deadline_exceeded);
}

/// Publish ONE ref naming a single-blob part through the real writer sequence (mirrors
/// `publishOneBlobPart` in `gtest_cas_gc_leak.cpp`, duplicated here because that helper has internal
/// linkage in its own translation unit).
ManifestId publishOneBlobPart(
    const PoolPtr & s, const RootNamespace & ns, const String & ref, const String & payload)
{
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/" + ref;
    auto build = s->beginPartWrite(info);
    DB::Cas::ManifestEntry e;
    e.path = "data.bin";
    e.placement = EntryPlacement::Blob;
    e.ref = DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(payload))};

    e.blob_size = payload.size();
    /// Wiring order (EDGE-BEFORE-OBSERVE): stageManifest -> precommitAdd -> putBlob -> promote.
    const ManifestId id = build->stageManifest({e});
    build->precommitAdd(ns, ref, id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(ns, ref, build->buildId(), id);
    return id;
}

TEST(CASObservability, RenewalCountersHaveExactPhysicalAndLogicalDeltas)
{
    const auto run = [](RenewalCounterBackend::Fault fault, uint64_t attempts, uint64_t retries, uint64_t resolved, uint64_t recovered)
    {
        auto backend = std::make_shared<RenewalCounterBackend>();
        backend->setAttemptTimeoutMs(renewalCounterBudget().attempt_timeout_ms);
        /// Captured by value: `boot_ms` is never mutated in this test, and the Pool can outlive this
        /// lambda's own stack frame (a background publish holds `shared_from_this()`), so a
        /// by-reference capture of a local would dangle.
        const uint64_t boot_ms = 100;
        auto store = Pool::open(backend, PoolConfig{
            .pool_prefix = "renewal-counter-" + std::to_string(attempts) + "-" + std::to_string(resolved),
            .server_root_id = "test",
            .mount_lease_ttl_ms = std::chrono::milliseconds(1000),
            .cas_request_budget = renewalCounterBudget(),
            .boot_ms_fn = []
            {
                return boot_ms;
            },
        });
        backend->fault = fault;
        const RenewalCounterSnapshot before = renewalCounters();
        EXPECT_NO_THROW(store->renewWatermarkOnce());
        const RenewalCounterSnapshot after = renewalCounters();
        expectRenewalCounterDelta(before, after, attempts, retries, resolved, recovered, 0);
    };

    run(RenewalCounterBackend::Fault::None, /*attempts=*/1, /*retries=*/0, /*resolved=*/0, /*recovered=*/0);
    run(RenewalCounterBackend::Fault::ThrowBefore, /*attempts=*/2, /*retries=*/1, /*resolved=*/0, /*recovered=*/1);
    run(RenewalCounterBackend::Fault::LandThenThrow, /*attempts=*/1, /*retries=*/0, /*resolved=*/1, /*recovered=*/1);
}

TEST(CASObservability, ExternalLeaseDeadlineCountsOnceWithoutReconstructingAttempts)
{
    auto backend = std::make_shared<RenewalCounterBackend>();
    backend->setAttemptTimeoutMs(renewalCounterBudget().attempt_timeout_ms);
    /// Held in a shared atomic, not a plain local: this test mutates it below, and the Pool can
    /// outlive this stack frame (a background publish holds `shared_from_this()`), so a by-reference
    /// capture of a local would dangle.
    auto boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
    auto store = Pool::open(backend, PoolConfig{
        .pool_prefix = "renewal-deadline-counter",
        .server_root_id = "test",
        .mount_lease_ttl_ms = std::chrono::milliseconds(1000),
        .cas_request_budget = renewalCounterBudget(),
        .boot_ms_fn = [boot_ms]
        {
            return boot_ms->load();
        },
    });

    /// The fence deadline is 1100 and the safety margin 20, so admission refuses once fewer than
    /// twenty milliseconds of lease remain. At 1090 only ten milliseconds remain, short of the margin
    /// however much a single attempt reserves, so nothing can be started and the logical renewal ends
    /// without reconstructing a sent attempt.
    boot_ms->store(1090);
    const RenewalCounterSnapshot before = renewalCounters();
    EXPECT_THROW(store->renewWatermarkOnce(), DB::Exception);
    const RenewalCounterSnapshot after = renewalCounters();
    expectRenewalCounterDelta(
        before, after, /*attempts=*/0, /*retries=*/0, /*resolved=*/0, /*recovered=*/0,
        /*deadline_exceeded=*/1);
}

}

/// B170/Task 1 (Part A audit events): `PartWriteTxn::stageManifest` writes a part-manifest body but never
/// emitted an audit row for it — the log could not answer "when was this manifest written." Verifies
/// the emitted `ManifestPut` event (exactly once per successful stage).
TEST(CASObservability, StageManifestEmitsManifestPut)
{
    std::shared_ptr<InMemoryBackend> b;
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = openPool(b);
    s->setEventSink([seen](const CasEvent & e)
    {
        seen->push(e);
    });

    const RootNamespace ns{"srv/tbl@cas@"};
    auto build = s->beginPartWrite(PartWriteInfo{.intended_ref = ns.string() + "/all_0_0_0", .intended_namespace = ns});
    ManifestEntry e;
    e.path = "f";
    e.placement = EntryPlacement::Inline;
    e.inline_bytes = "AAA";
    const ManifestId id = build->stageManifest({e});
    s->setEventSink(nullptr);

    const std::vector<CasEvent> observed = seen->snapshot();
    EXPECT_EQ(std::count_if(observed.begin(), observed.end(),
        [](const CasEvent & x){ return x.type == CasEventType::ManifestPut; }), 1);

    const auto it = std::find_if(observed.begin(), observed.end(),
        [](const CasEvent & x){ return x.type == CasEventType::ManifestPut; });
    ASSERT_NE(it, observed.end());
    EXPECT_EQ(it->object_kind, CasEventObjectKind::Manifest);
    EXPECT_EQ(it->object_hash, manifestRefDebugString(id.ref));
    EXPECT_FALSE(it->token.empty());
}

/// `PartWriteTxn::abandon` removes a live precommit's owner binding (the correctness-bearing step) but never
/// audited the removal — the log could not distinguish "never precommitted" from "precommitted then
/// abandoned." Verifies the emitted `PrecommitRemoved` event (exactly once, only when a precommit was
/// actually live).
TEST(CASObservability, AbandonEmitsPrecommitRemoved)
{
    std::shared_ptr<InMemoryBackend> b;
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = openPool(b);

    const RootNamespace ns{"srv/tbl@cas@"};
    auto build = s->beginPartWrite(PartWriteInfo{.intended_ref = ns.string() + "/all_0_0_0", .intended_namespace = ns});
    ManifestEntry e;
    e.path = "f";
    e.placement = EntryPlacement::Inline;
    e.inline_bytes = "AAA";
    const ManifestId id = build->stageManifest({e});
    build->precommitAdd(ns, "all_0_0_0", id);

    s->setEventSink([seen](const CasEvent & x)
    {
        seen->push(x);
    });
    build->abandon();
    s->setEventSink(nullptr);

    const std::vector<CasEvent> observed = seen->snapshot();
    EXPECT_EQ(std::count_if(observed.begin(), observed.end(),
        [](const CasEvent & x){ return x.type == CasEventType::PrecommitRemoved; }), 1);

    const auto it = std::find_if(observed.begin(), observed.end(),
        [](const CasEvent & x){ return x.type == CasEventType::PrecommitRemoved; });
    ASSERT_NE(it, observed.end());
    EXPECT_EQ(it->namespace_, ns.string());
    EXPECT_EQ(it->ref_name, "all_0_0_0");
    EXPECT_EQ(it->object_kind, CasEventObjectKind::Root);
    EXPECT_EQ(it->object_hash, manifestRefDebugString(id.ref));
}

/// A build that never precommitted has nothing to remove: `abandon` must not fabricate a
/// `PrecommitRemoved` row for a binding that was never live.
TEST(CASObservability, AbandonWithoutPrecommitEmitsNoPrecommitRemoved)
{
    std::shared_ptr<InMemoryBackend> b;
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = openPool(b);

    const RootNamespace ns{"srv/tbl@cas@"};
    auto build = s->beginPartWrite(PartWriteInfo{.intended_ref = ns.string() + "/all_0_0_0", .intended_namespace = ns});
    ManifestEntry e;
    e.path = "f";
    e.placement = EntryPlacement::Inline;
    e.inline_bytes = "AAA";
    build->stageManifest({e});   /// staged, never precommitted

    s->setEventSink([seen](const CasEvent & x)
    {
        seen->push(x);
    });
    build->abandon();
    s->setEventSink(nullptr);

    const std::vector<CasEvent> observed = seen->snapshot();
    EXPECT_EQ(std::count_if(observed.begin(), observed.end(),
        [](const CasEvent & x){ return x.type == CasEventType::PrecommitRemoved; }), 0);
}

/// A republication that supersedes a stale retired entry is one physical condemnation: the supersede branch in
/// `closeBlob` (`CasBlobInDegree.cpp`) must not also go through the fresh-condemn observation, which would emit
/// `blob_retire` beside `blob_retire_replaced` and count `CASGCRetiredCondemned` twice. Drives the same condemn-A /
/// republish-B / drop-B sequence as `CASGCLeak.ResurrectReplacedIncarnationReclaimed`, then isolates the ONE round
/// that folds B's create+drop and supersedes A's stale retired entry: that round must emit exactly one
/// `blob_retire_replaced` (carrying the STALE token A in `detail["superseded_token"]`), ZERO
/// `blob_retire` for this hash, one `CASGCRetireReplaced` increment, and NO `CASGCRetiredCondemned`
/// double-count.
TEST(CASObservability, ResurrectSupersedeEmitsOnlyRetireReplacedWithOldToken)
{
    std::shared_ptr<InMemoryBackend> b;
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = openPool(b);
    const RootNamespace ns{"test/tbl"};
    const String P = "republish-payload-audit";

    DB::Cas::tests::OperationForTest head_op(*b);

    /// 1. Publish ref r1 -> token A referenced; drop it; ONE GC round condemns A (retired, not deleted).
    publishOneBlobPart(s, ns, "r1", P);
    const auto hA = (*head_op).head(s->layout().blobKey(idOf(P)), Retry::standard());
    ASSERT_TRUE(hA.has_value());
    s->dropRef(ns, "r1");
    s->renewWatermarkOnce();

    Gc gc(s, hexToU128("000000000000000000000000000000ab"));
    {
        const RoundReport rep = gc.runRegularRound();
        ASSERT_TRUE(rep.acquired_lease);
    }
    ASSERT_TRUE(DB::Cas::tests::objectPresent(*b, *DB::Cas::tests::intentKeyOfCurrentBody(*b, s->layout(), idOf(P))))
        << "precondition: token A must be condemned before republication";

    /// 2. RESURRECT: r2 dedup-hits P while A is condemned -> mints a fresh incarnation B; drop it too.
    publishOneBlobPart(s, ns, "r2", P);
    const auto hB = (*head_op).head(s->layout().blobKey(idOf(P)), Retry::standard());
    ASSERT_TRUE(hB.has_value());
    ASSERT_NE(PersistedEtag::capture(hB->etag).value, PersistedEtag::capture(hA->etag).value)
        << "republication must mint a new incarnation token B";
    s->dropRef(ns, "r2");
    s->renewWatermarkOnce();

    /// 3. The NEXT round folds r2's create+drop in one pass and must SUPERSEDE A's stale retired entry
    /// with a fresh condemn of B (peek, not the fresh-transition job). Capture events + the
    /// counters for exactly THIS round.
    using ProfileEvents::global_counters;
    const auto condemned_before = global_counters[ProfileEvents::CASGCRetiredCondemned];
    const auto replaced_before  = global_counters[ProfileEvents::CASGCRetireReplaced];

    s->setEventSink([seen](const CasEvent & e)
    {
        seen->push(e);
    });
    const RoundReport rep = gc.runRegularRound();
    s->setEventSink(nullptr);
    ASSERT_TRUE(rep.acquired_lease);

    const auto condemned_after = global_counters[ProfileEvents::CASGCRetiredCondemned];
    const auto replaced_after  = global_counters[ProfileEvents::CASGCRetireReplaced];

    /// Phase 3 (mixed-algo pools): event `object_hash` renders are `blobIdOf(ref)` ("<algoName>:<hex>"),
    /// never a bare hex.
    const String hash_hex = DB::Cas::blobIdOf(DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(P))});
    const auto is_this_blob = [&](const CasEvent & e){ return e.object_hash == hash_hex; };

    const std::vector<CasEvent> observed = seen->snapshot();
    EXPECT_EQ(std::count_if(observed.begin(), observed.end(),
        [&](const CasEvent & e){ return is_this_blob(e) && e.type == CasEventType::BlobRetire; }), 0)
        << "supersede must not also emit blob_retire (that is the fresh-condemn hook's event)";

    std::vector<CasEvent> replaced_events;
    std::copy_if(observed.begin(), observed.end(), std::back_inserter(replaced_events),
        [&](const CasEvent & e){ return is_this_blob(e) && e.type == CasEventType::BlobRetireReplaced; });
    ASSERT_EQ(replaced_events.size(), 1u) << "exactly one blob_retire_replaced for the supersede";
    /// The event's token text is dialect-qualified ("emulated:<value>", matching `Etag::render`
    /// and `PersistedEtag`'s wire word).
    EXPECT_EQ(replaced_events[0].token, hB->etag.render())
        << "the event's own token is the fresh CURRENT token B";
    ASSERT_TRUE(replaced_events[0].detail.count("superseded_token"));
    EXPECT_FALSE(replaced_events[0].detail.at("superseded_token").empty());
    EXPECT_EQ(replaced_events[0].detail.at("superseded_token"), hA->etag.render())
        << "superseded_token must name the stale token (A) that republication replaced";

    EXPECT_EQ(replaced_after - replaced_before, 1u) << "CASGCRetireReplaced increments exactly once";
    EXPECT_EQ(condemned_after - condemned_before, 0u)
        << "supersede peek must not fresh-condemn -- CASGCRetiredCondemned must not double-count";

    /// Size units: supersede-minted and fresh-condemn entries share one persisted `RetiredSet`, so both carry the
    /// payload size, not the physical size `backend.head(...)` reports. The superseded entry (now naming the fresh
    /// token B) must carry the LOGICAL size -- the payload length, with the pool's blob header stripped -- exactly
    /// like a fresh condemn of the same blob would.
    const std::vector<RetiredEntry> retired = currentRetiredSet(*b, s->layout(), /*shard*/0);
    const auto it = std::find_if(retired.begin(), retired.end(),
        [&](const RetiredEntry & e){ return e.kind == ObjectKind::Blob && e.ref == DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(P))}; });
    ASSERT_NE(it, retired.end()) << "the superseded entry must be present in the current retired set";
    EXPECT_EQ(it->token.value, PersistedEtag::capture(hB->etag).value) << "the persisted entry names the fresh CURRENT token B";
    EXPECT_EQ(it->size, P.size())
        << "supersede must persist the LOGICAL size (payload length, header stripped), matching what "
           "a fresh condemn of the same blob would carry -- not the raw physical (header-included) size";
}

/// Task 3 (Part B, `clickhouse-disks cas-inspect`): `caInspectToJson` is a FREE function (no
/// disk/backend involved) that decodes any CA bucket object at `key` and renders it as JSON, purely
/// by matching `key` against `Layout`'s prefixes/key-shapes and calling the matching `decode*`.
/// These tests drive it directly against real encoder output (one per recognized key shape) plus the
/// unknown-key fail-closed path — the same function the CLI command (`CommandCaInspect.cpp`) calls.

/// The legacy mutable ref-shard object is gone (snapshot+log ref model); inspect now decodes the two
/// immutable ref objects. A `_snap/<id>.proto` renders as a ref-table snapshot...
TEST(CASObservability, CaInspectDecodesRefSnapshotToJson)
{
    using DB::Cas::tests::committedRow;
    using DB::Cas::tests::minimalLiveSnapshot;
    Layout layout("p");
    const RootNamespace ns{"srv/tbl@cas@"};
    const RefTxnId snap_id{1, 7};
    const RefTableSnapshot snap = minimalLiveSnapshot(ns.string(), snap_id,
        {committedRow("all_0_0_0", ManifestRef{.writer_epoch = 1, .build_sequence = 2, .manifest_ordinal = 1})});
    const String key = layout.refSnapshotKey(DB::Cas::tests::fixture::fixtureLife(ns), snap_id);
    const String json = caInspectToJson(
        layout, key, encodeRefTableSnapshot(snap), DB::Cas::tests::fixture::fixtureLife(ns));
    EXPECT_NE(json.find(R"("object":"ref_snapshot")"), String::npos) << json;
    EXPECT_NE(json.find(R"("namespace":"srv/tbl@cas@")"), String::npos) << json;
    EXPECT_NE(json.find(R"("snapshot_id":{"writer_epoch":1,"ref_sequence":7})"), String::npos) << json;
    EXPECT_NE(json.find(R"("ref_name":"all_0_0_0")"), String::npos) << json;
    EXPECT_NE(json.find(R"("precommits":[])"), String::npos) << json;
    EXPECT_EQ(json.find("\"lifecycle\""), String::npos)
        << "generation-8 snapshot inspection must not recreate lifecycle state retired from the snapshot DTO";
}

/// ...and a `_log/<txn-id>` renders as a ref-transaction log.
TEST(CASObservability, CaInspectDecodesRefLogToJson)
{
    Layout layout("p");
    const RootNamespace ns{"srv/tbl@cas@"};
    const RefTxnId txn_id{1, 8};
    RefLogTxn txn;
    txn.ns = ns.string();
    txn.txn_id = txn_id;
    RefOp add;
    add.kind = RefOpKind::OwnerTransition;
    add.new_binding = RefOwnerBinding{RefOwnerKind::Precommit, "all_0_0_0",
        ManifestRef{.writer_epoch = 1, .build_sequence = 2, .manifest_ordinal = 1}};
    txn.ops = {add};
    const String key = layout.refLogKey(DB::Cas::tests::fixture::fixtureLife(ns), txn_id);
    const String json = caInspectToJson(
        layout, key, encodeRefLogTxn(txn), DB::Cas::tests::fixture::fixtureLife(ns));
    EXPECT_NE(json.find("ref_log"), String::npos);
    EXPECT_NE(json.find("owner_transition"), String::npos);
    EXPECT_NE(json.find("all_0_0_0"), String::npos);
}

TEST(CASObservability, CaInspectDecodesPartManifestToJson)
{
    Layout layout("p");
    const RootNamespace ns{"srv/tbl@cas@"};

    PartManifest m;
    m.ref = ManifestRef{.writer_epoch = 1, .build_sequence = 2, .manifest_ordinal = 3};
    m.root_namespace_id = ns;
    ManifestEntry inline_entry;
    inline_entry.path = "data.bin";
    inline_entry.placement = EntryPlacement::Inline;
    inline_entry.inline_bytes = "hello";
    ManifestEntry blob_entry;
    blob_entry.path = "payload.bin";
    blob_entry.placement = EntryPlacement::Blob;
    blob_entry.ref = DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of("payload.bin"))};
    blob_entry.blob_size = 5;
    m.entries = {inline_entry, blob_entry};
    m.payload_digest = computePayloadDigest(m);

    const ManifestId id{.root_namespace = ns, .ref = m.ref};
    const String key = layout.manifestKey(id);
    const String json = caInspectToJson(layout, key, encodePartManifest(m));
    EXPECT_NE(json.find("\"root_namespace_id\""), String::npos);
    EXPECT_NE(json.find("data.bin"), String::npos);
    EXPECT_NE(json.find("\"manifest_ordinal\":3"), String::npos);
    /// `EntryPlacement` renders as its full wire word (`inline`/`blob`), not the enumerator spelling.
    EXPECT_NE(json.find(R"("placement":"inline")"), String::npos) << json;
    EXPECT_NE(json.find(R"("placement":"blob")"), String::npos) << json;
}

TEST(CASObservability, CaInspectDecodesMountLeaseToJson)
{
    Layout layout("p");
    MountLease lease;
    lease.server_uuid = hexToU128("000000000000000000000000000000ab");
    lease.writer_epoch = 5;
    lease.write_attempt_id = hexToU128("00112233445566778899aabbccddeeff");
    lease.hostname = "host1";
    lease.pid = 123;

    const String key = layout.mountKey("srid1");
    const String json = caInspectToJson(layout, key, encodeMountLease(lease));
    EXPECT_NE(json.find("\"writer_epoch\":5"), String::npos);
    EXPECT_NE(json.find("\"write_attempt_id\":\"00112233445566778899aabbccddeeff\""), String::npos);
    EXPECT_NE(json.find("host1"), String::npos);
}

TEST(CASObservability, CaInspectDecodesGcStateToJson)
{
    Layout layout("p");
    GcState state;
    state.round = 42;
    state.gc_shards = 4;

    const String key = layout.gcStateKey();
    const String json = caInspectToJson(layout, key, encodeGcState(state));
    EXPECT_NE(json.find("\"round\":42"), String::npos);
    EXPECT_NE(json.find("\"gc_shards\":4"), String::npos);
}

/// `ObjectKind`/`ProvenanceOp` render as their full wire words, not the enumerator spelling. Loops
/// over every `ProvenanceOp` value so each one ends up pinned, not just whichever one a single case
/// would have picked.
TEST(CASObservability, CaInspectDecodesEnvelopeHeaderWithEveryProvenanceOpWord)
{
    Layout layout("p");
    const BlobRef ref{BlobHashAlgo::CityHash128, BlobDigest::fromU128(u128Of("envelope-inspect"))};
    const String key = layout.blobKey(ref);

    const std::vector<std::pair<ProvenanceOp, String>> ops = {
        {ProvenanceOp::Other, "other"},
        {ProvenanceOp::Insert, "insert"},
        {ProvenanceOp::Merge, "merge"},
        {ProvenanceOp::Mutation, "mutation"},
        {ProvenanceOp::Attach, "attach"},
        {ProvenanceOp::Repack, "repack"},
    };
    for (const auto & [op, word] : ops)
    {
        EnvelopeHeader h;
        h.kind = ObjectKind::Blob;
        h.provenance = Provenance{.op = op};
        const String bytes = encodeEnvelopeHeader(h, 256);

        const String json = caInspectToJson(layout, key, bytes);
        EXPECT_NE(json.find(R"("kind":"blob")"), String::npos) << json;
        EXPECT_NE(json.find("\"op\":\"" + word + "\""), String::npos) << json;
    }
}

TEST(CASObservability, CaInspectUnknownKeyThrows)
{
    Layout layout("p");
    EXPECT_THROW(caInspectToJson(layout, "p/not/a/ca/object", "xxxx"), DB::Exception);   /// BAD_ARGUMENTS
}

TEST(CASObservability, IntentKeysClassifyAsBlobIntent)
{
    const Layout layout("p");
    const BlobRef ref{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(7))};
    const CanonicalIdentity identity{Dialect::ETag, "616263"};
    EXPECT_EQ(classifyCasNs(layout.blobIntentKey(ref, identity), layout.poolPrefix()), CasNs::BlobIntent);
    EXPECT_EQ(classifyCasNs(layout.blobIntentsPrefix(), layout.poolPrefix()), CasNs::BlobIntent);
    EXPECT_EQ(classifyCasNs(layout.blobKey(ref), layout.poolPrefix()), CasNs::Blob) << "positive control";
    EXPECT_EQ(CAS_NS_COUNT, 7u);
}

/// A pool prefix may contain the name of a key family; only the components after the prefix classify a key.
TEST(CASObservability, KeysClassifyByTheComponentAfterThePoolPrefix)
{
    const Layout layout("tenant/blob-intents/archive");
    const BlobRef ref{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(7))};
    const CanonicalIdentity identity{Dialect::ETag, "616263"};
    const String & prefix = layout.poolPrefix();
    EXPECT_EQ(classifyCasNs(layout.blobKey(ref), prefix), CasNs::Blob);
    EXPECT_EQ(classifyCasNs(layout.blobsPrefix(), prefix), CasNs::Blob);
    EXPECT_EQ(classifyCasNs(layout.gcStateKey(), prefix), CasNs::Gc);
    EXPECT_EQ(classifyCasNs(layout.namespaceRootPrefix(), prefix), CasNs::Root);
    EXPECT_EQ(classifyCasNs(layout.poolMetaKey(), prefix), CasNs::Other);
    EXPECT_EQ(classifyCasNs(layout.blobIntentKey(ref, identity), prefix), CasNs::BlobIntent) << "positive control";

    auto instrumented = std::make_shared<InstrumentedBackend>(std::make_shared<InMemoryBackend>(), prefix);
    CasRequests requests = DB::Cas::tests::openRequestsForTest(instrumented);
    CasOperation op = requests.admit();
    using ProfileEvents::global_counters;
    const uint64_t blob_put = global_counters[ProfileEvents::CASBlobPut];
    const uint64_t intent_put = global_counters[ProfileEvents::CASBlobIntentPut];
    ASSERT_TRUE(std::holds_alternative<Committed>(op.create(layout.blobKey(ref), "x", Retry::once())));
#if !WITH_COVERAGE
    EXPECT_EQ(global_counters[ProfileEvents::CASBlobPut] - blob_put, 1u);
    EXPECT_EQ(global_counters[ProfileEvents::CASBlobIntentPut] - intent_put, 0u);
#else
    (void)blob_put;
    (void)intent_put;
#endif
}

TEST(CASObservability, IntentRequestsCountInTheirOwnClass)
{
    auto instrumented = std::make_shared<InstrumentedBackend>(std::make_shared<InMemoryBackend>(), "p");
    CasRequests requests = DB::Cas::tests::openRequestsForTest(instrumented);
    CasOperation op = requests.admit();

    const Layout layout("p");
    const BlobRef ref{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(7))};
    const CanonicalIdentity identity{Dialect::ETag, "616263"};
    const String key = layout.blobIntentKey(ref, identity);

    using ProfileEvents::global_counters;
    const auto count = [](ProfileEvents::Event event) -> uint64_t { return global_counters[event]; };
    const auto intent_get = count(ProfileEvents::CASBlobIntentGet);
    const auto intent_put = count(ProfileEvents::CASBlobIntentPut);
    const auto intent_delete = count(ProfileEvents::CASBlobIntentDelete);
    const auto intent_list = count(ProfileEvents::CASBlobIntentList);
    const auto blob_get = count(ProfileEvents::CASBlobGet);
    const auto blob_put = count(ProfileEvents::CASBlobPut);
    const auto blob_delete = count(ProfileEvents::CASBlobDelete);
    const auto blob_list = count(ProfileEvents::CASBlobList);
    const auto other_put_deduplicated = count(ProfileEvents::CASOtherPutDeduplicated);

    ASSERT_TRUE(std::holds_alternative<Committed>(op.create(key, "x", Retry::once())));
    /// An equal-occupant create: a 412 the protocol sends routinely, then the resolve read.
    const WriteResult again = op.create(key, "x", Retry::once());
    const auto * conflict = std::get_if<Conflict>(&again);
    ASSERT_NE(conflict, nullptr);
    ASSERT_TRUE(std::holds_alternative<Object>(conflict->seen)) << "positive control: the occupant was read";
    ASSERT_TRUE(op.read(key, Retry::once()).has_value());
    ASSERT_EQ(op.list(layout.blobIntentsPrefix(), "", 10, Retry::once()).keys.size(), 1u);
    op.removeManyWriteOnce({layout.writeOnceBlobIntentKey(ref, identity)}, Retry::once());
    EXPECT_FALSE(op.read(key, Retry::once()).has_value()) << "positive control: the delete happened";

#if !WITH_COVERAGE
    EXPECT_EQ(count(ProfileEvents::CASBlobIntentPut) - intent_put, 2u);
    EXPECT_EQ(count(ProfileEvents::CASBlobIntentGet) - intent_get, 3u);
    EXPECT_EQ(count(ProfileEvents::CASOtherPutDeduplicated) - other_put_deduplicated, 0u);
    EXPECT_EQ(count(ProfileEvents::CASBlobIntentList) - intent_list, 1u);
    EXPECT_EQ(count(ProfileEvents::CASBlobIntentDelete) - intent_delete, 1u);
    EXPECT_EQ(count(ProfileEvents::CASBlobGet) - blob_get, 0u);
    EXPECT_EQ(count(ProfileEvents::CASBlobPut) - blob_put, 0u);
    EXPECT_EQ(count(ProfileEvents::CASBlobDelete) - blob_delete, 0u);
    EXPECT_EQ(count(ProfileEvents::CASBlobList) - blob_list, 0u);
#else
    (void)intent_get; (void)intent_put; (void)intent_delete; (void)intent_list;
    (void)blob_get; (void)blob_put; (void)blob_delete; (void)blob_list; (void)other_put_deduplicated;
#endif
}

TEST(CASObservability, IntentCountersAreRegistered)
{
    const std::vector<std::string_view> names{
        "CASGCIntentCreated", "CASGCIntentConfirmedExisting", "CASGCIntentUnconfirmedCarry", "CASGCIntentDeleted",
        "CASGCIntentLeftOnSpare", "CASGCIntentDeletedOnSpare", "CASGCIntentTokenRejected", "CASBlobReuseIntentPresent",
        "CASBlobReuseTokenRejected"};
    for (const std::string_view name : names)
    {
        std::optional<ProfileEvents::Event> found;
        for (ProfileEvents::Event event = ProfileEvents::Event(0); event < ProfileEvents::end(); ++event)
            if (ProfileEvents::getName(event) == name)
                found = event;
        ASSERT_TRUE(found.has_value()) << name << " is not a registered ProfileEvent";
        EXPECT_FALSE(ProfileEvents::getDocumentation(*found).empty()) << name;
    }
}

namespace
{

/// Fails the `HEAD` of one key, or the write of one key, with a local fault that the request layer does not retry.
/// Set before the round starts.
class FreshJobFaultBackend final : public InMemoryBackend
{
public:
    String fail_head_of;
    String fail_write_of;
    std::atomic<size_t> faults{0};

    std::optional<RawMeta> head(const String & key, TransportAccess & access) override
    {
        if (key == fail_head_of)
        {
            ++faults;
            throw std::runtime_error("injected HEAD failure");
        }
        return InMemoryBackend::head(key, access);
    }

    std::expected<String, RawConflict> write(
        const String & key, const String & bytes, const std::optional<String> & expected_value, TransportAccess & access) override
    {
        if (key == fail_write_of)
        {
            ++faults;
            throw std::runtime_error("injected write failure");
        }
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }
};

constexpr size_t kFreshBlobs = 8;

String freshPayload(size_t i)
{
    return fmt::format("fresh-transition-payload-{}", i);
}

struct FreshTransitionPool
{
    std::shared_ptr<FreshJobFaultBackend> backend;
    PoolPtr store;
    std::unique_ptr<Gc> gc;
};

/// One folded part per blob, then every part dropped, so the next round brings each blob to zero with no row. Blob
/// 0 then has no body and blob 1 a body shorter than the pool's envelope.
FreshTransitionPool prepareFreshTransitions(uint64_t width)
{
    FreshTransitionPool pool;
    pool.backend = std::make_shared<FreshJobFaultBackend>();
    pool.store = Pool::open(pool.backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test",
                                                     .gc_fold_max_defer_rounds = 0, .gc_io_concurrency = width});
    const RootNamespace ns{"srv/fresh"};
    for (size_t i = 0; i < kFreshBlobs; ++i)
        publishOneBlobPart(pool.store, ns, fmt::format("r{}", i), freshPayload(i));
    pool.store->renewWatermarkOnce();
    pool.gc = std::make_unique<Gc>(pool.store, hexToU128("000000000000000000000000000000ab"));
    EXPECT_TRUE(pool.gc->runRegularRound().acquired_lease);

    DB::Cas::tests::OperationForTest op(*pool.backend);
    for (const size_t i : {0, 1})
    {
        const String key = pool.store->layout().blobKey(idOf(freshPayload(i)));
        const auto meta = (*op).head(key, Retry::standard());
        EXPECT_TRUE(meta.has_value());
        EXPECT_EQ((*op).remove(key, meta->etag, Retry::standard()), Removal::Removed);
        if (i == 1)
            EXPECT_TRUE(std::holds_alternative<Committed>((*op).create(key, "short", Retry::standard())));
    }
    for (size_t i = 0; i < kFreshBlobs; ++i)
        pool.store->dropRef(ns, fmt::format("r{}", i));
    pool.store->renewWatermarkOnce();
    return pool;
}

bool isFreshTransitionTrail(CasEventType type)
{
    return type == CasEventType::IndegZero || type == CasEventType::GcRetireObserve || type == CasEventType::BlobRetire
        || type == CasEventType::CorruptDecode;
}

struct FreshTrail
{
    /// Per blob, its trail events in order, as `type` or `type:outcome`.
    std::map<String, std::vector<String>> by_blob;
    size_t indeg_zero = 0;
    std::map<String, UInt64> reduce;
};

void runFreshTransitionRound(uint64_t width, FreshTrail & trail)
{
    FreshTransitionPool pool = prepareFreshTransitions(width);
    auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
    pool.store->setEventSink([seen](const CasEvent & e) { seen->push(e); });
    pool.gc->setPhaseSink([&](const GcPhaseRecord & rec)
    {
        if (rec.phase == "fold_reduce")
            trail.reduce = rec.metrics;
    });
    const RoundReport report = pool.gc->runRegularRound();
    pool.gc->setPhaseSink({});
    pool.store->setEventSink(nullptr);
    ASSERT_TRUE(report.acquired_lease);

    std::map<String, String> names;
    for (size_t i = 0; i < kFreshBlobs; ++i)
        names[blobIdOf(idOf(freshPayload(i)))] = fmt::format("blob {}", i);
    const std::vector<CasEvent> events = seen->snapshot();
    std::map<String, std::vector<size_t>> positions;
    for (size_t i = 0; i < events.size(); ++i)
    {
        const CasEvent & e = events[i];
        const auto name = names.find(e.object_hash);
        if (name == names.end() || !isFreshTransitionTrail(e.type))
            continue;
        trail.indeg_zero += e.type == CasEventType::IndegZero;
        String entry = toString(e.type);
        if (e.type == CasEventType::GcRetireObserve)
            entry += ":" + e.outcome;
        trail.by_blob[name->second].push_back(entry);
        positions[name->second].push_back(i);
    }
    for (const auto & [name, at] : positions)
        EXPECT_EQ(at.back() - at.front() + 1, at.size()) << name << ": its trail events are not adjacent";
}

}

/// Each fresh transition leaves `IndegZero`, `GcRetireObserve`, then `BlobRetire` or `CorruptDecode`, adjacent, and
/// the same sequence at every width.
TEST(CASObservability, FreshTransitionTrailIsTheSameAtWidthOneAndEight)
{
    FreshTrail one;
    FreshTrail eight;
    ASSERT_NO_FATAL_FAILURE(runFreshTransitionRound(1, one));
    ASSERT_NO_FATAL_FAILURE(runFreshTransitionRound(8, eight));

    std::map<String, std::vector<String>> expected;
    expected["blob 0"] = {"indegree_zero", "gc_retire_observe:absent"};
    expected["blob 1"] = {"indegree_zero", "gc_retire_observe:present", "corrupt_decode"};
    for (size_t i = 2; i < kFreshBlobs; ++i)
        expected[fmt::format("blob {}", i)] = {"indegree_zero", "gc_retire_observe:present", "blob_retire"};
    for (const FreshTrail * trail : {&one, &eight})
    {
        SCOPED_TRACE(trail == &one ? "width 1" : "width 8");
        EXPECT_EQ(trail->by_blob, expected);
        EXPECT_EQ(trail->indeg_zero, kFreshBlobs);
        EXPECT_EQ(trail->reduce.at("candidate_head_takes"), trail->indeg_zero);
    }
}

/// A fresh transition whose `HEAD` or intent `PUT` throws fails the round and leaves no trail event naming its blob.
/// The intake's `root_remove` of the dropped part names the blob too; it comes before the fold and is not checked.
TEST(CASObservability, AFailedFreshTransitionJobLeavesNoTrail)
{
    for (const uint64_t width : {1, 8})
    {
        for (const bool fail_head : {true, false})
        {
            SCOPED_TRACE(fmt::format("width {}, failing {}", width, fail_head ? "HEAD" : "PUT"));
            FreshTransitionPool pool = prepareFreshTransitions(width);
            const BlobRef target = idOf(freshPayload(3));
            const String key = pool.store->layout().blobKey(target);
            if (fail_head)
            {
                pool.backend->fail_head_of = key;
            }
            else
            {
                DB::Cas::tests::OperationForTest op(*pool.backend);
                const auto meta = (*op).head(key, Retry::standard());
                ASSERT_TRUE(meta.has_value());
                pool.backend->fail_write_of = pool.store->layout().blobIntentKey(target, *meta->etag.canonical());
            }
            auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
            pool.store->setEventSink([seen](const CasEvent & e) { seen->push(e); });
            EXPECT_ANY_THROW(pool.gc->runRegularRound());
            pool.store->setEventSink(nullptr);

            EXPECT_GE(pool.backend->faults.load(), 1u) << "positive control: the fault was reached";
            const String id = blobIdOf(target);
            const std::vector<CasEvent> events = seen->snapshot();
            for (const CasEvent & e : events)
                EXPECT_FALSE(isFreshTransitionTrail(e.type) && e.object_hash == id) << toString(e.type) << " names the failed blob";
        }
    }
}
