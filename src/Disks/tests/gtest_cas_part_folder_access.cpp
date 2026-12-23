#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Parts/PartFolderAccess.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasPoolMetaFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/tests/cas_killable_query.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Common/CurrentMemoryTracker.h>
#include <Common/MemoryTracker.h>
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <Common/ProfileEvents.h>
#include <base/scope_guard.h>
#include <Poco/Exception.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <utility>
#include <future>
#include <latch>
#include <optional>
#include <thread>
#include <type_traits>
#include <vector>

namespace DB::ErrorCodes
{
    extern const int FILE_DOESNT_EXIST;
    extern const int ABORTED;
    extern const int BAD_ARGUMENTS;
    extern const int CAS_OWNERSHIP_CONFLICT;
    extern const int CORRUPTED_DATA;
    extern const int LOGICAL_ERROR;
    extern const int MEMORY_LIMIT_EXCEEDED;
    extern const int NETWORK_ERROR;
    extern const int NO_REPLICA_HAS_PART;
    extern const int QUERY_WAS_CANCELLED;
    extern const int TIMEOUT_EXCEEDED;
}

namespace ProfileEvents
{
extern const Event CASRefRollbackBestEffortDropFailed;
extern const Event CASPartFolderCacheMisses;
extern const Event CASPartFolderCacheOversizedBypasses;
extern const Event CASPartFolderCacheInvalidations;
extern const Event CASPartFolderCacheValidationMismatches;
extern const Event CASRelinkConfirmRefusedStateLockBusy;
extern const Event CASRelinkConfirmRefusedSlotUnreadable;
extern const Event CASBlobsReused;
extern const Event CASBlobsWritten;
extern const Event CASInlineFilesWrittenBytes;
extern const Event CASManifestsWritten;
}

using namespace DB;
using namespace DB::Cas::tests;

namespace
{

Cas::ManifestEntry inlineEntry(const String & path, const String & bytes)
{
    Cas::ManifestEntry e;
    e.path = path;
    e.placement = Cas::EntryPlacement::Inline;
    e.ref = DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(bytes))};

    e.blob_size = bytes.size();
    e.inline_bytes = bytes;
    return e;
}

/// Publish `entries` as committed ref `ns/ref` through the real writer protocol.
Cas::ManifestId publishPart(const Cas::PoolPtr & store, const Cas::RootNamespace & ns,
                            const String & ref, std::vector<Cas::ManifestEntry> entries)
{
    auto build = store->beginPartWrite(Cas::PartWriteInfo{.intended_ref = ns.string() + "/" + ref,
                                                  .intended_namespace = ns, .op = Cas::ProvenanceOp::Insert});
    const Cas::ManifestId id = build->stageManifest(entries);
    build->precommitAdd(ns, ref, id);
    build->promote(ns, ref, build->buildId(), id);
    return id;
}

/// The manifest `key` commits now, or nullopt when it commits none.
std::optional<Cas::ManifestId> committedManifest(const Cas::CachedPartFolderAccess & access, const Cas::PartRefKey & key)
{
    const auto resolved = access.resolve(key, Cas::Freshness::ForceFresh);
    return resolved ? std::optional<Cas::ManifestId>(resolved->manifest_id) : std::nullopt;
}

Cas::CachedPartFolderAccess::CacheParams cacheOn()
{
    return {.cache_bytes = 64ULL << 20, .max_entries = 10000, .max_entry_bytes = 16ULL << 20,
            .explain_enabled = true};
}

/// Every mutating backend op throws once armed — models a correlated backend outage during the
/// transaction's compensating rollback (dropRef must append a removal, which mutates the backend).
/// While armed, the store is unreachable for every mutation: a transport-class failure, so the request
/// engine settles it by a read (which fails too) and reissues until the call's own retry window closes.
/// A test arming it therefore drives the engine's clock, or pays that window in real time.
class RollbackFaultBackend final : public Cas::InMemoryBackend
{
public:
    std::atomic<bool> armed{false};

    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value,
                                             Cas::TransportAccess & access) override
    {
        failIfArmed();
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }

    RawRemoval remove(const String & key, const String & expected_value, Cas::TransportAccess & access) override
    {
        failIfArmed();
        return InMemoryBackend::remove(key, expected_value, access);
    }

private:
    void failIfArmed()
    {
        if (armed.load())
            throw Exception(ErrorCodes::ABORTED, "injected backend outage");
    }
};

/// Task 7 (`publishEntries` abandons its build on exception): forces publishEntries's PROMOTE step
/// specifically -- not the earlier stageManifest/precommitAdd writes -- to observe a proven ref-log
/// conflict. `skip` lets the FIRST matching '_log/' PUT (precommitAdd's OwnerTransition-to-Precommit)
/// land normally; the fault then fires on the SECOND (promote's atomic precommit->committed move).
/// Mirrors `RefWriterTestBackend::corrupt_key_substr` (gtest_cas_ref_writer.cpp, reproduced locally
/// because that class lives in a different translation unit): landing a DIFFERENT object at the
/// intended key makes `putIfAbsentControlled`'s resolve-before-reissue observe a proven conflict
/// (CORRUPTED_DATA) rather than the ambiguous-timeout shape, which would instead wedge the whole
/// table's append lane.
class PromoteConflictOnceBackend final : public Cas::InMemoryBackend
{
public:
    String fault_key_substr;
    int skip = 0;
    int fault_count = 0;
    /// Every create ATTEMPTED at a matching key, faulted or not. It is how a test observes that a
    /// cleanup path ran its ref-log append at all, on a table where that append can no longer succeed.
    int matching_put_attempts = 0;

    /// Sabotages the sole write primitive, so the fault fires whichever verb (`create`/`replace`) issued it.
    std::expected<String, Cas::Backend::RawConflict> write(const String & key, const String & bytes,
                                                            const std::optional<String> & expected_value,
                                                            Cas::TransportAccess & access) override
    {
        if (!expected_value && !fault_key_substr.empty() && key.find(fault_key_substr) != String::npos)
        {
            ++matching_put_attempts;
            if (skip > 0)
                --skip;
            else if (fault_count > 0)
            {
                --fault_count;
                /// The qualified call bypasses virtual dispatch entirely (unlike a re-entrant call
                /// through the vtable), landing a foreign object at the key before the response is lost.
                InMemoryBackend::write(key, bytes + String("\x01_FOREIGN_DIFFERENT"), expected_value, access);
                throw Poco::TimeoutException("PromoteConflictOnceBackend: a foreign different object landed; response lost");
            }
        }
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }
};

/// The same shape as `PromoteConflictOnceBackend`, except its fault is a whitelisted SYNCHRONOUS
/// REJECTION -- an S3-classified malformed request, which `classifyConditionalWriteResult` proves was
/// never applied. That distinction is the whole reason this second backend exists: a proven DIFFERENT
/// OBJECT is a breach of mount write-exclusivity and fences the whole mount closed, so every cleanup
/// append after it is refused at the gate and becomes unobservable. A definite rejection is an ordinary
/// failed write -- nothing is fenced, nothing is wedged, the table stays usable -- so the cleanup
/// appends that follow DO reach the store and can be counted.
class PromoteDefiniteFailureBackend final : public Cas::InMemoryBackend
{
public:
    String fault_key_substr;
    int skip = 0;
    int fault_count = 0;
    int matching_put_attempts = 0;

    /// Sabotages the sole write primitive, so the fault fires whichever verb (`create`/`replace`) issued it.
    std::expected<String, Cas::Backend::RawConflict> write(const String & key, const String & bytes,
                                                            const std::optional<String> & expected_value,
                                                            Cas::TransportAccess & access) override
    {
        if (!expected_value && !fault_key_substr.empty() && key.find(fault_key_substr) != String::npos)
        {
            ++matching_put_attempts;
            if (skip > 0)
                --skip;
            else if (fault_count > 0)
            {
                --fault_count;
                throw DB::S3Exception("PromoteDefiniteFailureBackend: simulated malformed request",
                                      Aws::S3::S3Errors::UNKNOWN, "MalformedXML");
            }
        }
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }
};

}

TEST(CASPartFolderAccess, RetainedHitCostsNoRequest)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("checksums.txt", "cs")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);

    /// Cold build: warms the retained view and the decode cache. Excluded from the counts below so
    /// they measure only the warm hits that follow.
    ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);

    backend->resetCounts();
    for (int i = 0; i < 4; ++i)
        ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);

    /// A retained hit costs no request at all -- not merely no manifest GET on this key, but no
    /// backend traffic of ANY kind (GET, HEAD, LIST, streamed GET) against ANY key.
    EXPECT_EQ(backend->getCount(manifest_key), 0u);
    EXPECT_EQ(backend->getTotal(), 0u);
    EXPECT_EQ(backend->headTotal(), 0u);
    EXPECT_EQ(backend->listTotal(), 0u);
    EXPECT_EQ(backend->getStreamTotal(), 0u);
    EXPECT_TRUE(access.explain(key).retained);
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::Hit);
}

TEST(CASPartFolderAccess, HitPathJournalEmptyAndCheapWhenExplainDisabled)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    /// Retention ON, explain journal OFF (the production default): the hit path must take neither the
    /// per-disk explain mutex nor write a journal entry (B2).
    Cas::CachedPartFolderAccess access(store,
        {.cache_bytes = 64ULL << 20, .max_entries = 10000, .max_entry_bytes = 16ULL << 20,
         .explain_enabled = false});
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("checksums.txt", "cs")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);

    backend->resetCounts();
    for (int i = 0; i < 5; ++i)
        ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);

    /// One body GET across the cold build and the hits (one cold load and four hits); the full no-request
    /// oracle is `RetainedHitCostsNoRequest`.
    EXPECT_EQ(backend->getCount(manifest_key), 1u);
    /// The journal is never written when disabled.
    EXPECT_EQ(access.explainJournalSizeForTest(), 0u);
    /// explain() still reports live retention truthfully, but the decision defaults to Miss (unwritten).
    EXPECT_TRUE(access.explain(key).retained);
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::Miss);
}

TEST(CASPartFolderAccess, GetViewServesCommittedFolder)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    publishPart(store, ns, "part_1",
                {inlineEntry("checksums.txt", "cs"), inlineEntry("count.txt", "1"), inlineEntry("txn_version.txt", "v1")});

    Cas::CachedPartFolderAccess access(store);
    const Cas::PartRefKey key{ns, "part_1"};

    auto view = access.getView(key, Cas::Freshness::CachedForLoad);
    ASSERT_NE(view, nullptr);
    EXPECT_NE(view->findFile("checksums.txt"), nullptr);
    EXPECT_EQ(view->inlineBytes("txn_version.txt"), std::optional<String>("v1"));

    /// Absent ref => nullptr, never an exception, never retained (nothing to retain in Phase 2).
    EXPECT_EQ(access.getView({ns, "absent"}, Cas::Freshness::CachedForLoad), nullptr);
    EXPECT_TRUE(access.existsRef(key, Cas::Freshness::CachedForLoad));
    EXPECT_FALSE(access.existsRef({ns, "absent"}, Cas::Freshness::ForceFresh));
    ASSERT_TRUE(access.resolve(key, Cas::Freshness::ForceFresh).has_value());
}

TEST(CASPartFolderAccess, GetViewFailsClosedOnMissingBody)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("checksums.txt", "cs")});

    /// Physically delete the live manifest body (a protocol violation). Retention is off and the
    /// decode cache is cold (publishing reads nothing through the reader), so every
    /// getView mode reaches the reader's miss path: one GET, no HEAD, FILE_DOESNT_EXIST.
    deleteManifestBody(*backend, layout, id);
    backend->resetCounts();

    Cas::CachedPartFolderAccess access(store);
    const Cas::PartRefKey key{ns, "part_1"};
    for (auto freshness : {Cas::Freshness::CachedForLoad,
                           Cas::Freshness::ForceFresh,
                           Cas::Freshness::StrictValidate})
        expectThrowsCode(ErrorCodes::FILE_DOESNT_EXIST, [&] { access.getView(key, freshness); });
    EXPECT_EQ(backend->headCount(layout.manifestKey(id)), 0u);
}

TEST(CASPartFolderAccess, WritePrimitivesRoundTrip)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    const Cas::PartRefKey key{ns, "part_1"};

    /// promoteBuild: the transaction's terminal publish step, through the facade.
    auto build = store->beginPartWrite(Cas::PartWriteInfo{.intended_ref = ns.string() + "/part_1",
                                                  .intended_namespace = ns, .op = Cas::ProvenanceOp::Insert});
    const Cas::ManifestId id = build->stageManifest({inlineEntry("checksums.txt", "cs")});
    build->precommitAdd(ns, "part_1", id);
    access.promoteBuild(*build, key, build->buildId(), id);
    ASSERT_TRUE(access.existsRef(key, Cas::Freshness::ForceFresh));

    /// dropRefIfPresent: replay-safe (absent ref is success, not failure).
    access.dropRefIfPresent(key);
    EXPECT_FALSE(access.existsRef(key, Cas::Freshness::ForceFresh));
    access.dropRefIfPresent(key);                              /// second drop: no-op, no throw
    EXPECT_FALSE(access.dropRefIfMatches(key, id.ref)) << "nothing to remove when absent";

    /// dropNamespace clears the whole namespace.
    publishPart(store, ns, "part_2", {inlineEntry("checksums.txt", "cs")});
    access.dropNamespace(ns);
    EXPECT_FALSE(access.existsRef({ns, "part_2"}, Cas::Freshness::ForceFresh));
}

TEST(CASPartFolderAccess, RepublishRefMovesCommittedRef)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src_part", {inlineEntry("checksums.txt", "cs"), inlineEntry("txn_version.txt", "v1")});

    EXPECT_FALSE(access.republishRef({ns, "absent"}, {ns, "dst"}));   /// absent source: nothing written

    ASSERT_TRUE(access.republishRef({ns, "src_part"}, {ns, "dst_part"}));
    EXPECT_FALSE(access.existsRef({ns, "src_part"}, Cas::Freshness::ForceFresh));
    auto view = access.getView({ns, "dst_part"}, Cas::Freshness::ForceFresh);
    ASSERT_NE(view, nullptr);
    EXPECT_NE(view->findFile("checksums.txt"), nullptr);
    EXPECT_EQ(view->inlineBytes("txn_version.txt"), std::optional<String>("v1"));   /// carried over
}

TEST(CASPartFolderAccess, RepointAbortsWhenCommittedRefMovedBeforePromote)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);

    publishPart(store, ns, "p", {inlineEntry("f", "v1")});
    const Cas::ManifestRef expected_old = access.resolve({ns, "p"}, Cas::Freshness::ForceFresh)->manifest_id.ref;

    /// A standalone rewrite of a committed part stages its new manifest first ...
    auto prepared = access.prepareEntries({ns, "p"}, {inlineEntry("f", "v2")}, Cas::ProvenanceOp::Other);
    /// ... and while it is in flight another writer takes the committed ref away (a rename or a drop).
    access.dropRef({ns, "p"});

    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { prepared.promote(Cas::PublishPolicy::replaceIfCurrent(expected_old)); });
    EXPECT_FALSE(access.existsRef({ns, "p"}, Cas::Freshness::ForceFresh))
        << "a repoint must not recreate a ref that was moved away under it";
}

TEST(CASPartFolderAccess, RepointAbortsWhenCommittedRefRepointedBeforePromote)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);

    publishPart(store, ns, "p", {inlineEntry("f", "v1")});
    const Cas::ManifestRef expected_old = access.resolve({ns, "p"}, Cas::Freshness::ForceFresh)->manifest_id.ref;

    auto prepared = access.prepareEntries({ns, "p"}, {inlineEntry("f", "v2")}, Cas::ProvenanceOp::Other);
    access.repointRef({ns, "p"}, {inlineEntry("f", "v3")}, Cas::ProvenanceOp::Other, expected_old);   /// the other writer wins

    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { prepared.promote(Cas::PublishPolicy::replaceIfCurrent(expected_old)); });
    auto view = access.getView({ns, "p"}, Cas::Freshness::ForceFresh);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->inlineBytes("f"), std::optional<String>("v3")) << "the newer binding must survive";
}

TEST(CASPartFolderAccess, RepublishRefIdempotentRedriveAndConflict)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);

    /// Re-drive: dst already committed with the SAME content (a prior attempt's promote landed,
    /// only dropRef(src) was interrupted) -- idempotent-skip: drop src, dst's manifest is untouched
    /// (all-tree-part-files Task 9: there is no separate mutable payload left to drift/re-sync --
    /// identical `entries` is the whole idempotency contract now).
    publishPart(store, ns, "src", {inlineEntry("f", "same")});
    publishPart(store, ns, "dst", {inlineEntry("f", "same")});
    const auto dst_id_before = access.resolve({ns, "dst"}, Cas::Freshness::ForceFresh)->manifest_id;
    ASSERT_TRUE(access.republishRef({ns, "src"}, {ns, "dst"}));
    EXPECT_FALSE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
    auto resolved = access.resolve({ns, "dst"}, Cas::Freshness::ForceFresh);
    EXPECT_EQ(resolved->manifest_id, dst_id_before) << "idempotent re-drive must not mint a fresh manifest";

    /// Conflict: dst committed with DIFFERENT content — fail closed, src untouched.
    publishPart(store, ns, "src2", {inlineEntry("f", "one")});
    publishPart(store, ns, "dst2", {inlineEntry("f", "two")});
    expectThrowsCode(ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.republishRef({ns, "src2"}, {ns, "dst2"}); });
    EXPECT_TRUE(access.existsRef({ns, "src2"}, Cas::Freshness::ForceFresh));
}

TEST(CASPartFolderAccess, DropRefExactDistinguishesRemovedGoneMismatch)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);

    publishPart(store, ns, "p", {inlineEntry("f", "v1")});
    const Cas::ManifestRef m1 = access.resolve({ns, "p"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    access.repointRef({ns, "p"}, {inlineEntry("f", "v2")}, Cas::ProvenanceOp::Other, m1);
    const Cas::ManifestRef m2 = access.resolve({ns, "p"}, Cas::Freshness::ForceFresh)->manifest_id.ref;

    EXPECT_EQ(access.dropRefExact({ns, "p"}, m1), Cas::Removal::Mismatch);
    EXPECT_TRUE(access.existsRef({ns, "p"}, Cas::Freshness::ForceFresh));
    EXPECT_EQ(access.dropRefExact({ns, "p"}, m2), Cas::Removal::Removed);
    EXPECT_FALSE(access.existsRef({ns, "p"}, Cas::Freshness::ForceFresh));
    EXPECT_EQ(access.dropRefExact({ns, "p"}, m2), Cas::Removal::Gone);
}

TEST(CASPartFolderAccess, RepublishRefKeepsItsDestinationWhenSourceRepointedAfterPublish)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);

    publishPart(store, ns, "src", {inlineEntry("f", "same")});
    std::optional<Cas::ManifestId> dst_committed;
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop, [&]
    {
        dst_committed = committedManifest(access, {ns, "dst"});
        access.repointRef({ns, "src"}, {inlineEntry("f", "newer")}, Cas::ProvenanceOp::Other, access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref);
    });
    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.republishRef({ns, "src"}, {ns, "dst"}); });
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop, nullptr);

    ASSERT_TRUE(dst_committed.has_value());
    EXPECT_EQ(committedManifest(access, {ns, "dst"}), dst_committed);
    EXPECT_EQ(access.getView({ns, "src"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("newer"));
}

TEST(CASPartFolderAccess, RepublishRefKeepsAPreexistingEqualDestinationOnMismatch)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);

    publishPart(store, ns, "src", {inlineEntry("f", "same")});
    const Cas::ManifestId dst_committed = publishPart(store, ns, "dst", {inlineEntry("f", "same")});
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop, [&]
    {
        access.repointRef({ns, "src"}, {inlineEntry("f", "newer")}, Cas::ProvenanceOp::Other, access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref);
    });
    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.republishRef({ns, "src"}, {ns, "dst"}); });
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop, nullptr);

    EXPECT_EQ(committedManifest(access, {ns, "dst"}), dst_committed);
    EXPECT_EQ(access.getView({ns, "src"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("newer"));
}

/// Rename A commits `dst`, rename B completes the move over that equal `dst` and drops `src`, and a third writer
/// binds the name `src` again. A then finds `src` naming another manifest: the conflict must leave B's result.
TEST(CASPartFolderAccess, RepublishRefNeverDropsADestinationAnotherRenameCompletedOver)
{
    for (const auto hook : {Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop,
                            Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish})
    {
        const bool after_promote = hook == Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop;
        SCOPED_TRACE(after_promote ? "A promoted dst itself" : "B committed dst before A's precommit");
        auto backend = std::make_shared<CountingBackend>();
        auto store = openPoolForTest(backend);
        const Cas::RootNamespace from{"srv/t1"};
        const Cas::RootNamespace to{"srv/t2"};
        Cas::CachedPartFolderAccess a(store);
        Cas::CachedPartFolderAccess b(store);
        publishPart(store, from, "src", {inlineEntry("f", "same")});

        std::optional<Cas::ManifestId> dst_committed;
        a.setHookForTest(hook, [&]
        {
            EXPECT_TRUE(b.republishRef({from, "src"}, {to, "dst"}));
            dst_committed = committedManifest(a, {to, "dst"});
            publishPart(store, from, "src", {inlineEntry("f", "reused")});
        });
        expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { a.republishRef({from, "src"}, {to, "dst"}); });
        a.setHookForTest(hook, nullptr);

        ASSERT_TRUE(dst_committed.has_value());
        EXPECT_EQ(committedManifest(a, {to, "dst"}), dst_committed);
        EXPECT_EQ(a.getView({from, "src"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("reused"));
        EXPECT_TRUE(store->livePrecommitsForTest(to).empty());
    }
}

/// A rename that failed after committing its destination is driven again by its caller: the second call meets that
/// destination, completes the move over it and mints no second manifest.
TEST(CASPartFolderAccess, RenameDrivenAgainAfterAFailedSourceDropCompletesOverItsOwnDestination)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace from{"srv/t1"};
    const Cas::RootNamespace to{"srv/t2"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, from, "src", {inlineEntry("f", "same")});

    std::optional<Cas::ManifestId> dst_committed;
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop, [&]
    {
        dst_committed = committedManifest(access, {to, "dst"});
        throw Exception(ErrorCodes::NETWORK_ERROR, "injected failure of the source drop");
    });
    expectThrowsCode(ErrorCodes::NETWORK_ERROR, [&] { access.renameCommittedRef({from, "src"}, {to, "dst"}); });
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop, nullptr);
    ASSERT_TRUE(dst_committed.has_value());
    EXPECT_EQ(committedManifest(access, {to, "dst"}), dst_committed);
    EXPECT_TRUE(access.existsRef({from, "src"}, Cas::Freshness::ForceFresh));

    const auto renamed = access.renameCommittedRef({from, "src"}, {to, "dst"});
    ASSERT_TRUE(renamed.has_value());
    EXPECT_TRUE(renamed->destination == dst_committed->ref);
    EXPECT_EQ(committedManifest(access, {to, "dst"}), dst_committed);
    EXPECT_FALSE(access.existsRef({from, "src"}, Cas::Freshness::ForceFresh));
}

/// With no destination to complete, the retry-later exception reaches the caller unchanged.
TEST(CASPartFolderAccess, RepublishRefRethrowsNetworkErrorWhenDestinationIsAbsent)
{
    auto backend = std::make_shared<PromoteDefiniteFailureBackend>();
    auto store = Cas::Pool::open(backend, Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const Cas::RootNamespace ns{"srv/t1"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "same")});

    backend->fault_key_substr = store->layout().namespaceStreamPrefix(fixture::fixtureLife(ns)) + "_log/";
    backend->skip = 1;
    backend->fault_count = 2;
    expectThrowsCode(ErrorCodes::NETWORK_ERROR, [&] { access.republishRef({ns, "src"}, {ns, "dst"}); });

    EXPECT_FALSE(access.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh));
    EXPECT_TRUE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh)) << "nothing was moved";
}

TEST(CASPartFolderAccess, RepublishRefCompletesWhenSourceAlreadyTakenByIdenticalMove)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    Cas::CachedPartFolderAccess other(store);

    publishPart(store, ns, "src", {inlineEntry("f", "same")});
    /// Between our destination publish and our source drop an identical rename (a queue re-drive) sees
    /// the byte-equal destination, removes the source and reports success.
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop, [&] { EXPECT_TRUE(other.republishRef({ns, "src"}, {ns, "dst"})); });
    EXPECT_TRUE(access.republishRef({ns, "src"}, {ns, "dst"}));
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeSourceDrop, nullptr);

    EXPECT_TRUE(access.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh)) << "the completed rename must not be compensated away";
    EXPECT_FALSE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
}

/// Two identical renames racing from the start never conflict: each either completes the move (true) or
/// finds the source already gone (false, when the other thread finished before it resolved the source).
TEST(CASPartFolderAccess, TwoIdenticalRepublishesNeverConflict)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess a(store);
    Cas::CachedPartFolderAccess b(store);
    publishPart(store, ns, "src", {inlineEntry("f", "same")});

    std::latch go{2};
    std::atomic<int> ok{0};
    std::atomic<int> source_gone{0};
    auto run = [&](Cas::CachedPartFolderAccess & access)
    {
        go.arrive_and_wait();
        if (access.republishRef({ns, "src"}, {ns, "dst"}))
            ++ok;
        else
            ++source_gone;
    };
    std::thread t1(run, std::ref(a));
    std::thread t2(run, std::ref(b));
    t1.join();
    t2.join();
    EXPECT_GE(ok.load(), 1) << "at least the first rename completes";
    EXPECT_EQ(ok.load() + source_gone.load(), 2) << "neither thread threw";
    EXPECT_TRUE(a.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh));
    EXPECT_FALSE(a.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
}

TEST(CASPartFolderAccess, RepublishRefRejectsDestinationPublishedWithOtherContentDuringPublish)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);

    publishPart(store, ns, "src", {inlineEntry("f", "mine")});
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, [&] { publishPart(store, ns, "dst", {inlineEntry("f", "other")}); });
    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.republishRef({ns, "src"}, {ns, "dst"}); });
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, nullptr);

    EXPECT_EQ(access.getView({ns, "src"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("mine"));
    EXPECT_EQ(access.getView({ns, "dst"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("other"));
}

TEST(CASPartFolderAccess, RepublishRefCompletesWhenIdenticalRenameTakesDestinationDuringPublish)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    Cas::CachedPartFolderAccess other(store);

    publishPart(store, ns, "src", {inlineEntry("f", "same")});
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, [&] { EXPECT_TRUE(other.republishRef({ns, "src"}, {ns, "dst"})); });
    EXPECT_TRUE(access.republishRef({ns, "src"}, {ns, "dst"}));
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, nullptr);

    EXPECT_EQ(access.getView({ns, "dst"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("same"));
    EXPECT_FALSE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
}

/// The source is confirmed once, after the destination's precommit is durable and before its promote; also when
/// source and destination share a namespace, where the confirm must not deadlock on the table this call writes.
TEST(CASPartFolderAccess, RepublishRefConfirmsItsSourceBetweenPrecommitAndPromote)
{
    for (const bool same_namespace : {false, true})
    {
        SCOPED_TRACE(same_namespace ? "same namespace" : "another namespace");
        auto backend = std::make_shared<CountingBackend>();
        auto store = openPoolForTest(backend);
        const Cas::RootNamespace from{"srv/t1"};
        const Cas::RootNamespace to{same_namespace ? "srv/t1" : "srv/t2"};
        Cas::CachedPartFolderAccess access(store);
        publishPart(store, from, "src", {inlineEntry("f", "same")});

        size_t confirmations = 0;
        bool precommit_live = false;
        bool committed = true;
        store->setConfirmAfterOwnershipCaptureHookForTest([&]
        {
            ++confirmations;
            for (const auto & [ref, manifest] : store->livePrecommitsForTest(to))
                precommit_live |= ref == "dst";
            committed = store->resolveRef(to, "dst").has_value();
        });
        SCOPE_EXIT({ store->setConfirmAfterOwnershipCaptureHookForTest(nullptr); });

        EXPECT_TRUE(access.republishRef({from, "src"}, {to, "dst"}));
        EXPECT_EQ(confirmations, 1u);
        EXPECT_TRUE(precommit_live) << "the confirmation ran before the destination precommit was durable";
        EXPECT_FALSE(committed) << "the confirmation ran after the destination promote";
        EXPECT_TRUE(access.existsRef({to, "dst"}, Cas::Freshness::ForceFresh));
        EXPECT_FALSE(access.existsRef({from, "src"}, Cas::Freshness::ForceFresh));
    }
}

/// A destination an identical move already committed gets no new source edge, so nothing is confirmed.
TEST(CASPartFolderAccess, RepublishRefOverAnEqualCommittedDestinationConfirmsNothing)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "same")});
    publishPart(store, ns, "dst", {inlineEntry("f", "same")});

    size_t confirmations = 0;
    store->setConfirmAfterOwnershipCaptureHookForTest([&] { ++confirmations; });
    SCOPE_EXIT({ store->setConfirmAfterOwnershipCaptureHookForTest(nullptr); });

    EXPECT_TRUE(access.republishRef({ns, "src"}, {ns, "dst"}));
    EXPECT_EQ(confirmations, 0u);
    EXPECT_FALSE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
}

/// A source repointed before the destination publish no longer names the manifest that was copied: the call
/// fails, takes back its precommit and leaves the source as the other writer made it.
TEST(CASPartFolderAccess, RepublishRefRefusesASourceRepointedBeforeThePromote)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace from{"srv/t1"};
    const Cas::RootNamespace to{"srv/t2"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, from, "src", {inlineEntry("f", "mine")});

    /// Heap-owned: a background publish can keep the pool, and so the sink, alive past this frame.
    auto seen = std::make_shared<SharedEventLog>();
    store->setEventSink([seen](const Cas::CasEvent & e) { seen->push(e); });
    SCOPE_EXIT({ store->setEventSink(nullptr); });
    const auto dst_events = [&](Cas::CasLogEventType type)
    {
        const std::vector<Cas::CasEvent> observed = seen->typed(type);
        return std::count_if(observed.begin(), observed.end(), [&](const Cas::CasEvent & e)
            { return e.namespace_ == to.string() && e.ref_name == "dst"; });
    };

    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, [&]
    {
        access.repointRef({from, "src"}, {inlineEntry("f", "newer")}, Cas::ProvenanceOp::Other,
            access.resolve({from, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref);
    });
    expectThrowsCode(DB::ErrorCodes::NO_REPLICA_HAS_PART, [&] { access.republishRef({from, "src"}, {to, "dst"}); });
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, nullptr);

    EXPECT_EQ(dst_events(Cas::CasLogEventType::PrecommitAdd), 1) << "positive control: the destination was precommitted";
    EXPECT_EQ(dst_events(Cas::CasLogEventType::RefPublish), 0) << "the destination was promoted, if only for a while";
    EXPECT_EQ(dst_events(Cas::CasLogEventType::PrecommitRemove), 1) << "the precommit was not abandoned";
    EXPECT_FALSE(access.existsRef({to, "dst"}, Cas::Freshness::ForceFresh));
    EXPECT_TRUE(store->livePrecommitsForTest(to).empty()) << "the refused republish left its precommit";
    EXPECT_EQ(access.getView({from, "src"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("newer"));
}

/// A confirmation that fails to read is not a refusal. With an equal destination already committed, the refusal path
/// would complete the move and drop the source; the failure instead propagates, and neither ref is touched.
TEST(CASPartFolderAccess, RepublishRefPropagatesAFailedSourceConfirmationAndDropsNothing)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace from{"srv/t1"};
    const Cas::RootNamespace to{"srv/t2"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, from, "src", {inlineEntry("f", "same")});

    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, [&]
    {
        publishPart(store, to, "dst", {inlineEntry("f", "same")});
    });
    SCOPE_EXIT({ access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, nullptr); });
    size_t confirmations = 0;
    store->setConfirmAfterOwnershipCaptureHookForTest([&]
    {
        ++confirmations;
        throw Exception(ErrorCodes::NETWORK_ERROR, "injected failure of the source confirmation");
    });
    SCOPE_EXIT({ store->setConfirmAfterOwnershipCaptureHookForTest(nullptr); });

    expectThrowsCode(ErrorCodes::NETWORK_ERROR, [&] { access.republishRef({from, "src"}, {to, "dst"}); });
    EXPECT_EQ(confirmations, 1u) << "positive control: the confirmation ran";
    EXPECT_TRUE(access.existsRef({from, "src"}, Cas::Freshness::ForceFresh)) << "a failed confirmation dropped the source";
    EXPECT_EQ(access.getView({to, "dst"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("same"));
    EXPECT_TRUE(store->livePrecommitsForTest(to).empty()) << "the failed republish left its precommit";
}

/// An abort that fails after a refusal does not replace the refusal; the handle's destructor takes the precommit back.
TEST(CASPartFolderAccess, RepublishRefRefusalSurvivesAFailedAbort)
{
    auto backend = std::make_shared<PromoteDefiniteFailureBackend>();
    auto store = Cas::Pool::open(backend, Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const Cas::RootNamespace from{"srv/t1"};
    const Cas::RootNamespace to{"srv/t2"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), to, store->liveWriterEpoch());
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, from, "src", {inlineEntry("f", "mine")});
    /// The destination's table is open before the fault is armed, so its next append is the precommit.
    publishPart(store, to, "seed", {inlineEntry("f", "seed")});

    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, [&]
    {
        access.repointRef({from, "src"}, {inlineEntry("f", "newer")}, Cas::ProvenanceOp::Other,
            access.resolve({from, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref);
    });
    SCOPE_EXIT({ access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, nullptr); });
    backend->fault_key_substr = store->layout().namespaceStreamPrefix(fixture::fixtureLife(to)) + "_log/";
    backend->skip = 1;         /// the destination precommit lands
    backend->fault_count = 1;  /// the abort's append fails
    const int attempts_before = backend->matching_put_attempts;

    expectThrowsCode(ErrorCodes::NO_REPLICA_HAS_PART, [&] { access.republishRef({from, "src"}, {to, "dst"}); });
    EXPECT_GE(backend->matching_put_attempts - attempts_before, 2) << "positive control: the abort's append was sent";
    EXPECT_FALSE(access.existsRef({to, "dst"}, Cas::Freshness::ForceFresh));
    EXPECT_TRUE(store->livePrecommitsForTest(to).empty()) << "nothing took the precommit back";
}

/// The confirm reads only the table its source resolution pinned, so a live source whose table was evicted is loaded
/// when it is resolved, and its confirmation costs only the mount-slot read.
TEST(CASPartFolderAccess, CopySourceOfAnEvictedTableIsLoadedWhenResolved)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = Cas::Pool::open(backend,
        Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test", .ref_table_cache_bytes = 1});
    const Cas::RootNamespace from{"srv/t1"};
    const Cas::RootNamespace other{"srv/t2"};
    Cas::CachedPartFolderAccess access(store);
    const Cas::ManifestId id = publishPart(store, from, "src", {inlineEntry("f", "live")});
    const auto requests = [&]
    {
        return backend->headTotal() + backend->getTotal() + backend->getStreamTotal() + backend->writeTotal()
            + backend->listTotal() + backend->deleteTotal() + backend->publishTotal();
    };
    /// A 1-byte budget is below one table's weight, so touching another table evicts the idle one.
    const auto evict_source = [&](const String & other_ref)
    {
        publishPart(store, other, other_ref, {inlineEntry("f", "other")});
        ASSERT_FALSE(store->refTableCachedForTest(from)) << "the source table was not evicted";
    };

    evict_source("y1");
    backend->resetCounts();
    ASSERT_TRUE(store->resolveRef(from, "src").has_value());
    const uint64_t load_requests = requests();
    ASSERT_GT(load_requests, 0u) << "positive control: loading an evicted table reads the store";

    evict_source("y2");
    backend->resetCounts();
    auto source = access.resolveCopySource({from, "src"});
    ASSERT_TRUE(source.has_value());
    EXPECT_TRUE(source->manifest_ref == id.ref);
    EXPECT_EQ(requests(), load_requests + 1) << "an evicted source is loaded, and its manifest read, when it is resolved";
    ASSERT_TRUE(store->refTableCachedForTest(from));

    backend->resetCounts();
    EXPECT_EQ(access.confirmCopySource(*source), Cas::ConfirmAnswer::Yes);
    EXPECT_EQ(requests(), 1u) << "a resolved source costs only the mount-slot read";
    source->manifest_ref = Cas::ManifestRef{id.ref.writer_epoch, id.ref.build_sequence, id.ref.manifest_ordinal + 1};
    EXPECT_EQ(access.confirmCopySource(*source), Cas::ConfirmAnswer::No)
        << "a loaded table still refuses a manifest the source does not commit";
}

/// The confirm a copy uses meets the source table's state lock held by a commit: it does not refuse, and it waits for
/// the lock with no ledger lock held, so an append to another table completes meanwhile.
TEST(CASPartFolderAccess, CopyConfirmWaitsForAHeldStateLockOutsideThePoolLock)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    const Cas::RootNamespace other{"srv/t2"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "live")});
    publishPart(store, other, "seed", {inlineEntry("f", "seed")});
    const auto source = access.resolveCopySource({ns, "src"});
    ASSERT_TRUE(source.has_value());

    std::promise<void> waiting;
    auto waiting_future = waiting.get_future();
    std::atomic<size_t> waits{0};
    store->setConfirmBeforeStateLockWaitHookForTest([&]
    {
        if (waits++ == 0)
            waiting.set_value();
    });
    SCOPE_EXIT({ store->setConfirmBeforeStateLockWaitHookForTest(nullptr); });

    std::promise<Cas::ConfirmAnswer> confirmed;
    auto confirmed_future = confirmed.get_future();
    std::promise<void> appended;
    auto appended_future = appended.get_future();
    std::thread confirmer;
    std::thread appender;
    SCOPE_EXIT({
        if (confirmer.joinable())
            confirmer.join();
        if (appender.joinable())
            appender.join();
    });
    bool parked = false;
    bool other_append_done = false;
    uint64_t busy_refusals = 0;
    auto fired = std::make_shared<std::atomic<bool>>(false);
    store->setInstallRegionProbeForTest([&, fired]
    {
        if (fired->exchange(true))
            return;
        ALLOW_ALLOCATIONS_IN_SCOPE;
        const uint64_t before = ProfileEvents::global_counters[ProfileEvents::CASRelinkConfirmRefusedStateLockBusy];
        confirmer = std::thread([&] { confirmed.set_value(access.confirmCopySource(*source)); });
        /// Bounded so that a confirm that never waits, or an append stuck behind it, fails the assertions below
        /// instead of hanging this commit.
        parked = waiting_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        if (parked)
        {
            appender = std::thread([&]
            {
                publishPart(store, other, "next", {inlineEntry("f", "next")});
                appended.set_value();
            });
            other_append_done = appended_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        }
        busy_refusals = ProfileEvents::global_counters[ProfileEvents::CASRelinkConfirmRefusedStateLockBusy] - before;
    });
    SCOPE_EXIT({ store->setInstallRegionProbeForTest(nullptr); });

    publishPart(store, ns, "y", {inlineEntry("f", "y")});
    ASSERT_TRUE(fired->load()) << "the install region never ran";
    ASSERT_TRUE(parked) << "the confirm did not find the state lock held";
    EXPECT_TRUE(other_append_done) << "an append to another table waited for the confirm";
    confirmer.join();
    EXPECT_EQ(confirmed_future.get(), Cas::ConfirmAnswer::Yes) << "the copy confirm refused a live source whose state lock was released";
    EXPECT_EQ(busy_refusals, 0u);
}

/// After the wait for the source table's state lock, the copy confirm still holds the table its source resolution
/// pinned, so an eviction before the next pass cannot turn a live source into a refusal.
TEST(CASPartFolderAccess, CopyConfirmKeepsTheSourceTableBetweenTheWaitAndTheNextPass)
{
    auto backend = std::make_shared<CountingBackend>();
    /// A 1-byte budget is below one table's weight, so touching another table evicts every idle one.
    auto store = Cas::Pool::open(backend,
        Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test", .ref_table_cache_bytes = 1});
    const Cas::RootNamespace ns{"srv/t1"};
    const Cas::RootNamespace other{"srv/t2"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "live")});
    const auto source = access.resolveCopySource({ns, "src"});
    ASSERT_TRUE(source.has_value());

    std::promise<void> waiting;
    auto waiting_future = waiting.get_future();
    std::atomic<size_t> waits{0};
    store->setConfirmBeforeStateLockWaitHookForTest([&]
    {
        if (waits++ == 0)
            waiting.set_value();
    });
    SCOPE_EXIT({ store->setConfirmBeforeStateLockWaitHookForTest(nullptr); });

    std::promise<void> publish_returned;
    auto publish_returned_future = publish_returned.get_future();
    std::atomic<size_t> passes_after_wait{0};
    bool publisher_released = false;
    bool evicted = false;
    store->setConfirmAfterStateLockWaitHookForTest([&]
    {
        if (passes_after_wait++ != 0)
            return;
        /// Once the commit that held the lock has returned, the confirm is the only possible holder of the table.
        publisher_released = publish_returned_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        publishPart(store, other, "evictor", {inlineEntry("f", "other")});
        evicted = !store->refTableCachedForTest(ns);
    });
    SCOPE_EXIT({ store->setConfirmAfterStateLockWaitHookForTest(nullptr); });

    std::promise<Cas::ConfirmAnswer> confirmed;
    auto confirmed_future = confirmed.get_future();
    std::thread confirmer;
    SCOPE_EXIT({
        if (confirmer.joinable())
            confirmer.join();
    });
    bool parked = false;
    auto fired = std::make_shared<std::atomic<bool>>(false);
    store->setInstallRegionProbeForTest([&, fired]
    {
        if (fired->exchange(true))
            return;
        ALLOW_ALLOCATIONS_IN_SCOPE;
        confirmer = std::thread([&] { confirmed.set_value(access.confirmCopySource(*source)); });
        parked = waiting_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    });
    SCOPE_EXIT({ store->setInstallRegionProbeForTest(nullptr); });

    publishPart(store, ns, "y", {inlineEntry("f", "y")});
    publish_returned.set_value();
    ASSERT_TRUE(fired->load()) << "the install region never ran";
    ASSERT_TRUE(parked) << "the confirm did not find the state lock held";
    confirmer.join();
    EXPECT_TRUE(publisher_released) << "the commit holding the lock did not return";
    EXPECT_EQ(passes_after_wait.load(), 1u);
    EXPECT_FALSE(evicted) << "the source table was evicted between the wait and the next pass";
    EXPECT_EQ(confirmed_future.get(), Cas::ConfirmAnswer::Yes) << "the copy confirm refused a live source";
}

/// Cache pressure between the capture of a copy source and its first confirmation does not evict the source table:
/// the confirmation finds it resident and costs only the mount-slot read.
TEST(CASPartFolderAccess, CopySourceSurvivesCachePressureBeforeItsConfirmation)
{
    auto backend = std::make_shared<CountingBackend>();
    /// A 1-byte budget is below one table's weight, so touching another table evicts every idle one.
    auto store = Cas::Pool::open(backend,
        Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test", .ref_table_cache_bytes = 1});
    const Cas::RootNamespace from{"srv/t1"};
    const Cas::RootNamespace other{"srv/t2"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, from, "src", {inlineEntry("f", "live")});
    const auto source = access.resolveCopySource({from, "src"});
    ASSERT_TRUE(source.has_value());

    publishPart(store, other, "pressure", {inlineEntry("f", "other")});
    const Cas::RootNamespace third{"srv/t3"};
    publishPart(store, third, "pressure", {inlineEntry("f", "third")});
    ASSERT_FALSE(store->refTableCachedForTest(other)) << "positive control: the budget evicts an idle table";
    EXPECT_TRUE(store->refTableCachedForTest(from));

    backend->resetCounts();
    EXPECT_EQ(access.confirmCopySource(*source), Cas::ConfirmAnswer::Yes);
    EXPECT_EQ(backend->headTotal() + backend->getTotal() + backend->getStreamTotal() + backend->writeTotal()
            + backend->listTotal() + backend->deleteTotal() + backend->publishTotal(), 1u);
}

/// The request deadline passes while the copy confirm waits for a source table's state lock held by a commit: once
/// the lock is free the confirm refuses at the deadline instead of answering from a later pass.
TEST(CASPartFolderAccess, CopyConfirmRefusesWhenItsDeadlinePassesDuringTheStateLockWait)
{
    auto backend = std::make_shared<CountingBackend>();
    auto boot_ms = std::make_shared<std::atomic<uint64_t>>(1'000'000);
    Cas::PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.boot_ms_fn = [boot_ms] { return boot_ms->load(); };
    /// Long enough that passing the request deadline leaves the mount fence open.
    config.mount_lease_ttl_ms = std::chrono::milliseconds(600'000);
    auto store = Cas::Pool::open(backend, std::move(config));
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "live")});
    const auto source = access.resolveCopySource({ns, "src"});
    ASSERT_TRUE(source.has_value());
    const uint64_t window_ms = store->poolConfig().cas_request_budget.request_window_ms;

    std::promise<void> waiting;
    auto waiting_future = waiting.get_future();
    std::atomic<size_t> waits{0};
    store->setConfirmBeforeStateLockWaitHookForTest([&]
    {
        if (waits++ == 0)
            waiting.set_value();
    });
    SCOPE_EXIT({ store->setConfirmBeforeStateLockWaitHookForTest(nullptr); });

    std::promise<Cas::ConfirmAnswer> confirmed;
    auto confirmed_future = confirmed.get_future();
    std::thread confirmer;
    SCOPE_EXIT({
        if (confirmer.joinable())
            confirmer.join();
    });
    bool parked = false;
    uint64_t busy_before = 0;
    auto fired = std::make_shared<std::atomic<bool>>(false);
    store->setInstallRegionProbeForTest([&, fired]
    {
        if (fired->exchange(true))
            return;
        ALLOW_ALLOCATIONS_IN_SCOPE;
        busy_before = ProfileEvents::global_counters[ProfileEvents::CASRelinkConfirmRefusedStateLockBusy];
        confirmer = std::thread([&]
        {
            try
            {
                confirmed.set_value(access.confirmCopySource(*source));
            }
            catch (...)
            {
                confirmed.set_exception(std::current_exception());
            }
        });
        parked = waiting_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        boot_ms->fetch_add(window_ms);
    });
    SCOPE_EXIT({ store->setInstallRegionProbeForTest(nullptr); });

    publishPart(store, ns, "y", {inlineEntry("f", "y")});
    ASSERT_TRUE(fired->load()) << "the install region never ran";
    ASSERT_TRUE(parked) << "the confirm did not find the state lock held";
    confirmer.join();
    EXPECT_EQ(confirmed_future.get(), Cas::ConfirmAnswer::Unknown);
    EXPECT_EQ(waits.load(), 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASRelinkConfirmRefusedStateLockBusy] - busy_before, 1u);
}

/// The request deadline has passed when the copy confirm first finds the source table's state lock held: it refuses
/// without waiting for the lock.
TEST(CASPartFolderAccess, CopyConfirmRefusesWithoutWaitingWhenItsDeadlinePassedBeforeTheStateLockWait)
{
    auto backend = std::make_shared<CountingBackend>();
    auto boot_ms = std::make_shared<std::atomic<uint64_t>>(1'000'000);
    Cas::PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.boot_ms_fn = [boot_ms] { return boot_ms->load(); };
    /// Long enough that passing the request deadline leaves the mount fence open.
    config.mount_lease_ttl_ms = std::chrono::milliseconds(600'000);
    auto store = Cas::Pool::open(backend, std::move(config));
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "live")});
    const auto source = access.resolveCopySource({ns, "src"});
    ASSERT_TRUE(source.has_value());
    const uint64_t window_ms = store->poolConfig().cas_request_budget.request_window_ms;

    std::atomic<size_t> waits{0};
    store->setConfirmBeforeStateLockWaitHookForTest([&] { ++waits; });
    SCOPE_EXIT({ store->setConfirmBeforeStateLockWaitHookForTest(nullptr); });
    /// Runs after the confirm froze its deadline and before it tries the state lock.
    store->setConfirmAfterOwnershipCaptureHookForTest([&] { boot_ms->fetch_add(window_ms); });
    SCOPE_EXIT({ store->setConfirmAfterOwnershipCaptureHookForTest(nullptr); });

    std::promise<Cas::ConfirmAnswer> confirmed;
    auto confirmed_future = confirmed.get_future();
    std::thread confirmer;
    SCOPE_EXIT({
        if (confirmer.joinable())
            confirmer.join();
    });
    bool answered_under_the_lock = false;
    uint64_t busy_before = 0;
    auto fired = std::make_shared<std::atomic<bool>>(false);
    store->setInstallRegionProbeForTest([&, fired]
    {
        if (fired->exchange(true))
            return;
        ALLOW_ALLOCATIONS_IN_SCOPE;
        busy_before = ProfileEvents::global_counters[ProfileEvents::CASRelinkConfirmRefusedStateLockBusy];
        confirmer = std::thread([&]
        {
            try
            {
                confirmed.set_value(access.confirmCopySource(*source));
            }
            catch (...)
            {
                confirmed.set_exception(std::current_exception());
            }
        });
        /// Bounded so that a confirm that waits for this held lock fails the assertions below instead of hanging.
        answered_under_the_lock = confirmed_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    });
    SCOPE_EXIT({ store->setInstallRegionProbeForTest(nullptr); });

    publishPart(store, ns, "y", {inlineEntry("f", "y")});
    ASSERT_TRUE(fired->load()) << "the install region never ran";
    confirmer.join();
    EXPECT_TRUE(answered_under_the_lock) << "the confirm waited for the state lock after its deadline";
    EXPECT_EQ(confirmed_future.get(), Cas::ConfirmAnswer::Unknown);
    EXPECT_EQ(waits.load(), 0u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASRelinkConfirmRefusedStateLockBusy] - busy_before, 1u);
}

/// Task 7: `publishEntries`'s `catch (...) { build->abandon(); throw; }` must leave no live-epoch
/// precommit binding behind when its promote fails -- only `abandon()` removes it (the build
/// destructor merely retires the build seq; GC never touches a live precommit). Drives the failure
/// through `republishRef` -> `publishEntries`, with the fault isolated to promote's own ref-log
/// append (precommitAdd's own append is let through first via `skip`).
TEST(CASPartFolderAccess, PublishEntriesAbandonsBuildOnPromoteFailure)
{
    auto backend = std::make_shared<PromoteConflictOnceBackend>();
    auto store = Cas::Pool::open(backend, Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const Cas::RootNamespace ns{"srv/t1"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());
    Cas::CachedPartFolderAccess access(store);

    publishPart(store, ns, "src", {inlineEntry("f", "same")});

    backend->fault_key_substr = store->layout().namespaceStreamPrefix(fixture::fixtureLife(ns)) + "_log/";
    backend->skip = 1;         /// let precommitAdd's own ref-log append land normally
    backend->fault_count = 1;  /// fault exactly promote's ref-log append
    const int attempts_before = backend->matching_put_attempts;

    /// republishRef(src, dst) drives publishEntries(dst, ...): precommitAdd succeeds, promote's
    /// appendRefOps observes a proven conflict and throws CORRUPTED_DATA -- publishEntries's catch must
    /// abandon() the build before rethrowing.
    expectThrowsCode(ErrorCodes::CORRUPTED_DATA, [&] { access.republishRef({ns, "src"}, {ns, "dst"}); });
    /// The anomaly fenced this runtime, so a post-fence `ForceFresh` read must refuse rather than
    /// authorizing its stale generation. The backend assertions below prove directly that `dst` never
    /// committed and that no append skipped around the damaged slot.
    expectThrowsCode(ErrorCodes::NETWORK_ERROR,
        [&] { (void)access.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh); });

    /// EXACTLY two ref-log create attempts reach the store: precommitAdd's own append and the promote's
    /// faulted one. Both of the cleanup appends that follow -- `promote`'s catch-abandon and the handle
    /// destructor's backstop -- are refused at the mount-fence gate before they reach the store, because
    /// proving a different object at our own key now fences the mount closed and schedules a remount
    /// (review I5: the append site self-heals like the wedge-resolve site instead of leaving this table
    /// blocked until a manual remount).
    ///
    /// COVERAGE NOTE, deliberately explicit: this count no longer DISCRIMINATES whether the catch-abandon
    /// ran. It used to (four attempts with it, three without), and that only worked because the
    /// catch-abandon could still reach the store and fail there, making the destructor retry. With the
    /// fence closed both cleanups are refused identically and unobservably, so the assertion below is a
    /// shape check, not the regression guard it was. The guard cannot be restored in THIS scenario --
    /// nothing the cleanup does is observable once the mount is fenced -- and it is not silently
    /// dropped: the property it protected is stated here, and reclaiming the binding is now the
    /// scheduled remount's job (a fresh incarnation re-derives the table and the stale-precommit sweep
    /// reclaims), not this best-effort abandon's.
    EXPECT_EQ(backend->matching_put_attempts, attempts_before + 2)
        << "only precommitAdd's append and the promote's faulted one may reach the store; every cleanup "
           "append after the anomaly is refused at the fence";
    EXPECT_FALSE(store->mayMutate()) << "the proven conflict must fence this mount closed";
    EXPECT_EQ(store->scheduleRemountCallCountForTest(), 1u)
        << "and must schedule exactly one remount -- the self-heal that replaces the manual one";

    /// And nothing was written ABOVE the damage: the occupant is the GREATEST log id in the namespace
    /// (keys render the id in fixed-width hex, so lexical order is id order). An append that carved a
    /// fresh id to get past the foreign object would sort above it.
    String greatest_key;
    size_t foreign_objects = 0;
    DB::Cas::tests::OperationForTest scan(*backend);
    for (String cursor;;)
    {
        const Cas::ListPage page = (*scan).list(backend->fault_key_substr, cursor, 1000, Cas::Retry::standard());
        for (const auto & listed : page.keys)
        {
            if (listed.key > greatest_key)
                greatest_key = listed.key;
            const auto body = (*scan).read(listed.key, Cas::Retry::standard());
            if (body && body->bytes.find("_FOREIGN_DIFFERENT") != String::npos)
                ++foreign_objects;
        }
        if (page.next_cursor.empty())
            break;
        cursor = page.next_cursor;
    }
    EXPECT_EQ(foreign_objects, 1u) << "the foreign object must still own the key it took";
    ASSERT_FALSE(greatest_key.empty());
    const auto greatest_body = (*scan).read(greatest_key, Cas::Retry::standard());
    ASSERT_TRUE(greatest_body.has_value());
    EXPECT_NE(greatest_body->bytes.find("_FOREIGN_DIFFERENT"), String::npos)
        << "the foreign occupant must still be the highest id in this table's stream: a log object above "
           "it would mean an append carved a fresh id around the damage instead of failing closed";
}

/// The DISCRIMINATING guard for the same duty, on the path where it can still be observed: a promote
/// failure that is an ordinary failed write rather than a breach of mount write-exclusivity. Nothing is
/// fenced and nothing is wedged, so both cleanup appends reach the store and the two worlds separate.
///
/// The fault covers TWO appends, and that is the whole construction:
///   with `promote`'s catch-abandon -- precommitAdd lands (skipped), promote's append is refused,
///   the catch-abandon's append is refused too, and the handle DESTRUCTOR's backstop retries and lands:
///   FOUR attempts, and no binding is left behind;
///   without it -- precommitAdd lands, promote's append is refused, and the destructor's backstop takes
///   the second fault and is refused: THREE attempts, and the precommit binding LEAKS.
/// So the count and the end state disagree between the two worlds, which is what makes this a guard
/// rather than a shape check. `livePrecommitsForTest` is the direct statement of the property --
/// `publishEntries` must not walk away from a live precommit binding -- and the count is what pins
/// WHERE the cleanup came from.
TEST(CASPartFolderAccess, PublishEntriesAbandonsBuildOnARetryablePromoteFailure)
{
    auto backend = std::make_shared<PromoteDefiniteFailureBackend>();
    auto store = Cas::Pool::open(backend, Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const Cas::RootNamespace ns{"srv/t1"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());
    Cas::CachedPartFolderAccess access(store);

    publishPart(store, ns, "src", {inlineEntry("f", "same")});

    backend->fault_key_substr = store->layout().namespaceStreamPrefix(fixture::fixtureLife(ns)) + "_log/";
    backend->skip = 1;         /// let precommitAdd's own ref-log append land normally
    backend->fault_count = 2;  /// fault promote's append AND the cleanup append that follows it
    const int attempts_before = backend->matching_put_attempts;

    /// A definite rejection is reported to the caller as a retry-later failure, not as corruption.
    expectThrowsCode(ErrorCodes::NETWORK_ERROR, [&] { access.republishRef({ns, "src"}, {ns, "dst"}); });
    EXPECT_FALSE(access.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh)) << "the failed promote never committed dst";

    EXPECT_TRUE(store->mayMutate()) << "an ordinary failed write must not fence the mount";
    EXPECT_EQ(store->scheduleRemountCallCountForTest(), 0u) << "and must not schedule a remount";
    EXPECT_FALSE(store->refLaneWedgedForTest(ns)) << "a definite rejection is proven non-durable: no wedge";

    EXPECT_EQ(backend->matching_put_attempts, attempts_before + 4)
        << "three attempts means only the destructor backstop ran -- publishEntries stopped abandoning "
           "the build at the promote site";
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty())
        << "publishEntries must not walk away from a live precommit binding";
}


/// ==== Task 12: the prepared-part-write handle (spec §relink-handle) ====
/// `prepareEntries` stops after `precommitAdd`, so the durable-but-unpromoted state -- the window the
/// relink confirm round-trip has to sit inside -- becomes an OWNED object instead of an interval inside
/// one call. Every test below pins one half of that ownership contract.

/// Prepare-then-promote must be indistinguishable from today's atomic `publishEntries`, and the state
/// BETWEEN the two halves must be exactly one live precommit and no committed ref.
TEST(CASPartFolderAccess, PrepareThenPromoteMatchesPublishEntries)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());

    const std::vector<Cas::ManifestEntry> entries{inlineEntry("f", "one"), inlineEntry("g", "two")};
    const Cas::CommitOutcome published = access.publishEntries({ns, "via_publish"}, entries, Cas::ProvenanceOp::Insert);

    auto prepared = access.prepareEntries({ns, "via_prepare"}, entries, Cas::ProvenanceOp::Insert);

    /// The interposition point: the manifest is durable and owned by a LIVE precommit, but nothing is
    /// committed yet. This is precisely the state the confirm round-trip runs in.
    EXPECT_TRUE(store->livePrecommitsForTest(ns).contains({"via_prepare", prepared.manifestId().ref}))
        << "prepareEntries must leave the precommit binding live -- it is the durable `+1`";
    EXPECT_FALSE(access.existsRef({ns, "via_prepare"}, Cas::Freshness::ForceFresh))
        << "prepareEntries must not commit the ref";

    const Cas::CommitOutcome promoted = prepared.promote();
    EXPECT_EQ(promoted.ns.string(), ns.string());
    EXPECT_EQ(promoted.ref, "via_prepare");
    EXPECT_EQ(promoted.manifest_ref, prepared.manifestId().ref);
    EXPECT_TRUE(promoted.created);
    EXPECT_EQ(promoted.created, published.created) << "the split must reproduce publishEntries's outcome shape";
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty()) << "promote moves the binding out of the precommit view";

    auto view = access.getView({ns, "via_prepare"}, Cas::Freshness::ForceFresh);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->inlineBytes("f"), std::optional<String>("one"));
    EXPECT_EQ(view->inlineBytes("g"), std::optional<String>("two"));
}

/// Abort is not "drop the handle": it must APPEND the exact precommit removal. An abandoned precommit
/// that keeps its `+1` is the retention-leak class (`BACKLOG {#unmatched-minus-one-retention-leak}`),
/// and the stale-precommit sweep is prior-epoch-scoped, so a same-epoch leak is never reclaimed.
/// Asserted through the ledger's own precommit view rather than inferred from a later `precommitAdd`.
TEST(CASPartFolderAccess, PrepareThenAbortAppendsThePrecommitRemoval)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());

    auto prepared = access.prepareEntries({ns, "part_1"}, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
    const Cas::ManifestId id = prepared.manifestId();
    ASSERT_TRUE(store->livePrecommitsForTest(ns).contains({"part_1", id.ref}));

    prepared.abort();

    EXPECT_FALSE(access.existsRef({ns, "part_1"}, Cas::Freshness::ForceFresh)) << "an aborted prepare commits nothing";
    EXPECT_FALSE(store->livePrecommitsForTest(ns).contains({"part_1", id.ref}))
        << "abort must append the EXACT precommit removal; a same-epoch precommit left behind retains its "
           "blobs forever (the prior-epoch-scoped stale sweep never reclaims it)";
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
    /// The precommit BODY survives (delete-after-sealed-decrements) -- the removal queues GC's `-1`,
    /// it does not writer-delete the manifest. Mirrors
    /// `CASPartWriteTxn.AbandonAppendsPrecommitRemovalAndKeepsLivePrecommitBody`.
    {
        DB::Cas::tests::OperationForTest op(*backend);
        EXPECT_TRUE((*op).head(store->layout().manifestKey(id), Cas::Retry::standard()).has_value());
    }
}

/// A killed query's abort on a healthy store does its whole cleanup on its own thread: when the call returns, the
/// precommit binding is gone, the build floor has advanced and no cleanup duty is left for another caller.
TEST(CASPartFolderAccess, KilledQueryAbandonOnSameThreadRemovesPrecommit)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());

    std::thread killed([&]
    {
        ThreadStatus thread_status;
        Cas::tests::CasKillableQuery query(getContext().context);
        auto prepared = access.prepareEntries({ns, "part_1"}, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
        ASSERT_TRUE(store->livePrecommitsForTest(ns).contains({"part_1", prepared.manifestId().ref}));
        const uint64_t floor_before = store->minActive();
        query.kill();

        EXPECT_NO_THROW(prepared.abort());
        EXPECT_FALSE(store->writerCleanupDutiesPendingForTest()) << "the abort left its removal to a later caller";
        EXPECT_GT(store->minActive(), floor_before) << "the aborted build still holds the floor";
        EXPECT_TRUE(store->livePrecommitsForTest(ns).empty()) << "the precommit binding stayed live";
    });
    killed.join();
}

/// A forgotten terminal must be impossible, not merely discouraged: `~PartWriteTxn` only retires the
/// build sequence, so the handle's own destructor is the last-resort owner of the precommit removal.
TEST(CASPartFolderAccess, DestroyingAnUnfinishedPreparedPartWriteAborts)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());

    std::optional<Cas::ManifestId> id;
    {
        auto prepared = access.prepareEntries({ns, "part_1"}, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
        id = prepared.manifestId();
        ASSERT_TRUE(store->livePrecommitsForTest(ns).contains({"part_1", id->ref}));
    }   /// neither promoted nor aborted

    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty())
        << "destruction without a terminal must still append the precommit removal";
    EXPECT_FALSE(access.existsRef({ns, "part_1"}, Cas::Freshness::ForceFresh));
}

/// The terminal flag is explicit and one-shot: a second `promote`/`abort` is a caller bug, not an
/// idempotent no-op, and must never re-drive the (already dead) transaction.
///
/// The rejection throws LOGICAL_ERROR, which aborts the whole process in debug/sanitizer builds
/// (Exception.cpp's handle_error_code) instead of behaving like a catchable exception -- so the
/// expectThrowsCode form only makes sense in a plain release build, and the DeathTest variant below
/// proves the SAME rejections positively abort under debug/sanitizer builds instead (same pattern as
/// CASWiringOpsDeathTest in gtest_ca_wiring.cpp).
#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(CASPartFolderAccess, PreparedPartWriteRejectsASecondTerminal)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());

    auto promoted = access.prepareEntries({ns, "promoted"}, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
    EXPECT_FALSE(promoted.isTerminal());
    promoted.promote();
    EXPECT_TRUE(promoted.isTerminal());
    expectThrowsCode(ErrorCodes::LOGICAL_ERROR, [&] { promoted.promote(); });
    expectThrowsCode(ErrorCodes::LOGICAL_ERROR, [&] { promoted.abort(); });

    auto aborted = access.prepareEntries({ns, "aborted"}, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
    aborted.abort();
    EXPECT_TRUE(aborted.isTerminal());
    expectThrowsCode(ErrorCodes::LOGICAL_ERROR, [&] { aborted.abort(); });
    expectThrowsCode(ErrorCodes::LOGICAL_ERROR, [&] { aborted.promote(); });

    EXPECT_TRUE(access.existsRef({ns, "promoted"}, Cas::Freshness::ForceFresh));
    EXPECT_FALSE(access.existsRef({ns, "aborted"}, Cas::Freshness::ForceFresh));
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
}
#else
TEST(CASPartFolderAccessDeathTest, PreparedPartWriteRejectsASecondTerminalAborts)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());

    auto promoted = access.prepareEntries({ns, "promoted"}, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
    promoted.promote();
    EXPECT_TRUE(promoted.isTerminal());
    CAS_EXPECT_DEATH(promoted.promote(), "owes exactly one terminal operation");
    CAS_EXPECT_DEATH(promoted.abort(), "owes exactly one terminal operation");

    auto aborted = access.prepareEntries({ns, "aborted"}, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
    aborted.abort();
    EXPECT_TRUE(aborted.isTerminal());
    CAS_EXPECT_DEATH(aborted.abort(), "owes exactly one terminal operation");
    CAS_EXPECT_DEATH(aborted.promote(), "owes exactly one terminal operation");

    EXPECT_TRUE(access.existsRef({ns, "promoted"}, Cas::Freshness::ForceFresh));
    EXPECT_FALSE(access.existsRef({ns, "aborted"}, Cas::Freshness::ForceFresh));
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
}
#endif

/// Move-only, and the move transfers the terminal duty in full: the moved-from handle is already
/// terminal (its destructor must not re-abort a transaction the destination now owns), while the
/// destination still owes exactly one terminal.
TEST(CASPartFolderAccess, PreparedPartWriteMoveTransfersTheTerminalDuty)
{
    static_assert(!std::is_copy_constructible_v<Cas::PreparedPartWrite>);
    static_assert(!std::is_copy_assignable_v<Cas::PreparedPartWrite>);

    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());

    auto source = access.prepareEntries({ns, "part_1"}, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
    const Cas::ManifestId id = source.manifestId();
    {
        Cas::PreparedPartWrite moved = std::move(source);
        /// NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move,hicpp-invalid-access-moved)
        EXPECT_TRUE(source.isTerminal()) << "a moved-from handle owes nothing";
#ifndef DEBUG_OR_SANITIZER_BUILD
        expectThrowsCode(ErrorCodes::LOGICAL_ERROR, [&] { source.abort(); });
#else
        /// LOGICAL_ERROR aborts the process in debug/sanitizer builds; EXPECT_DEATH forks, so the
        /// parent's state (and the rest of this test) is unaffected.
        CAS_EXPECT_DEATH(source.abort(), "owes exactly one terminal operation");
#endif
        EXPECT_TRUE(store->livePrecommitsForTest(ns).contains({"part_1", id.ref}))
            << "the moved-from handle must not have aborted the transaction it handed over";
        EXPECT_EQ(moved.manifestId().ref, id.ref);
        moved.promote();
    }   /// the moved-from handle's destructor also runs here: it must be a no-op, not a second abort

    EXPECT_TRUE(access.existsRef({ns, "part_1"}, Cas::Freshness::ForceFresh));
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
}

TEST(CASPartFolderAccess, ExplainRecordsDecisions)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, {.explain_enabled = true});
    publishPart(store, ns, "part_1", {inlineEntry("checksums.txt", "cs")});
    const Cas::PartRefKey key{ns, "part_1"};

    access.getView(key, Cas::Freshness::CachedForLoad);
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::Miss);       /// cold build
    EXPECT_FALSE(access.explain(key).retained);                                    /// Phase 3: never

    access.getView(key, Cas::Freshness::ForceFresh);
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::ForceFreshRead);

    access.getView(key, Cas::Freshness::StrictValidate);
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::StrictBypass);

    access.dropRef(key);
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::Invalidated);
    EXPECT_GT(access.explain(key).estimated_bytes, 0u);
}

TEST(CASPartFolderAccess, BaselineRequestCountsWithoutRetention)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("checksums.txt", "cs")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);

    backend->resetCounts();
    constexpr int n = 5;
    for (int i = 0; i < n; ++i)
        ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);

    /// Retention off: one manifest-body GET (the decode cache absorbs the rest) and no manifest
    /// HEAD at all — a cached decode is served without a request.
    EXPECT_EQ(backend->getCount(manifest_key), 1u);
    EXPECT_EQ(backend->headCount(manifest_key), 0u);
}

/// ==== Phase 4 (retention) semantics battery: spec §Testing acceptance criteria ====

/// REMOVED (all-tree-part-files Task 9):
/// `MutableRefreshWithoutManifestRead` and `WriteThroughEraseThenRebuild` proved the cache facade's
/// `LastDecision::MutableRefresh` fast path -- a cheap re-check that could serve a retained view whose
/// manifest was unchanged but whose separate mutable payload had drifted, without a manifest re-read.
/// That whole two-tier freshness model is gone: every per-part file is an ordinary manifest entry now,
/// so ANY content change is a manifest change (`repointRef`) and the existing manifest-id staleness
/// check (`getView`'s `cached->manifestId() == resolved->manifest_id` compare) is the only freshness
/// check left -- there is no cheaper "payload-only" path to test separately. Coverage that remains
/// valid: `MismatchRebuildAfterRepublish` below proves the cache correctly rebuilds when the manifest
/// id changes under a retained view (the one case the deleted tests' "erase => cold rebuild" half also
/// exercised); `gtest_cas_repoint.cpp` (Task 3) proves `repointRef` erases the affected view on success.
TEST(CASPartFolderAccess, MismatchRebuildAfterRepublish)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    publishPart(store, ns, "part_1", {inlineEntry("f", "orig")});
    const Cas::PartRefKey key{ns, "part_1"};

    ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);   /// retained

    /// Drop + republish the SAME ref name with DIFFERENT content through the raw Core protocol (no
    /// facade => no write-through erase): the retained entry survives with a manifest_id that no
    /// longer resolves — the next CachedForLoad hits the manifest-changed compare (step 2c).
    store->dropRef(ns, "part_1");
    const auto id2 = publishPart(store, ns, "part_1", {inlineEntry("f", "DIFFERENT")});
    const String manifest_key2 = layout.manifestKey(id2);
    backend->resetCounts();
    const uint64_t mismatches_before = ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheValidationMismatches];
    const uint64_t misses_before = ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheMisses];

    auto view = access.getView(key, Cas::Freshness::CachedForLoad);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheValidationMismatches] - mismatches_before, 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheMisses] - misses_before, 1u) << "also a miss";
    ASSERT_NE(view->findFile("f"), nullptr);
    EXPECT_EQ(view->findFile("f")->inline_bytes, "DIFFERENT");    /// never the stale view
    EXPECT_EQ(backend->getCount(manifest_key2), 1u);              /// one new manifest GET
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::Miss);   /// rebuilt, now retained
    EXPECT_TRUE(access.explain(key).retained);
}

/// The decode cache is keyed by id and an id names one content forever, so a warm reader serves
/// `ForceFresh` from the immutable decode with no manifest request even after the body object is
/// gone. A retained-view hit is not what is being tested here: `ForceFresh` bypasses the view cache
/// and rebuilds the view from the pool's manifest cache.
TEST(CASPartFolderAccess, ForceFreshServesImmutableDecodeWithoutManifestRequestsAfterBodyDeletion)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);

    ASSERT_NE(access.getView(key, Cas::Freshness::ForceFresh), nullptr);   /// warms the decode cache
    deleteManifestBody(*backend, layout, id);   /// protocol violation: live body vanishes
    backend->resetCounts();

    auto view = access.getView(key, Cas::Freshness::ForceFresh);
    ASSERT_NE(view, nullptr);
    EXPECT_NE(view->findFile("f"), nullptr);
    EXPECT_EQ(backend->getCount(manifest_key), 0u);
    EXPECT_EQ(backend->headCount(manifest_key), 0u);
    EXPECT_EQ(access.explain(key).last_decision, Cas::CachedPartFolderAccess::LastDecision::ForceFreshRead);

    /// `StrictValidate` serves the same immutable decode: an id names one content, so once the id is
    /// resolved there is nothing stricter left to prove about the body. It bypasses retention, so its
    /// recorded decision differs from the `ForceFresh` one above.
    auto strict_view = access.getView(key, Cas::Freshness::StrictValidate);
    ASSERT_NE(strict_view, nullptr);
    EXPECT_EQ(strict_view->manifest().get(), view->manifest().get());
    EXPECT_EQ(backend->getCount(manifest_key), 0u);
    EXPECT_EQ(backend->headCount(manifest_key), 0u);
    EXPECT_EQ(access.explain(key).last_decision, Cas::CachedPartFolderAccess::LastDecision::StrictBypass);
}

/// With the decode cache disabled a prior read leaves nothing behind, so the deleted body surfaces
/// as FILE_DOESNT_EXIST in every mode: the miss path is the same fail-closed path a cold reader takes.
TEST(CASPartFolderAccess, DeletedBodyFailsClosedInEveryModeWhenDecodeCacheDisabled)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = DB::Cas::Pool::open(backend,
        DB::Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test", .manifest_decode_cache_bytes = 0});
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);   /// retention off: every mode reaches the reader
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};

    ASSERT_NE(access.getView(key, Cas::Freshness::ForceFresh), nullptr);
    deleteManifestBody(*backend, layout, id);
    backend->resetCounts();

    for (auto freshness : {Cas::Freshness::CachedForLoad,
                           Cas::Freshness::ForceFresh,
                           Cas::Freshness::StrictValidate})
        expectThrowsCode(ErrorCodes::FILE_DOESNT_EXIST, [&] { access.getView(key, freshness); });
    EXPECT_EQ(backend->headCount(layout.manifestKey(id)), 0u);
    EXPECT_EQ(backend->getCount(layout.manifestKey(id)), 3u);   /// one GET per attempt, nothing cached
}

TEST(CASPartFolderAccess, AbsenceIsNeverRetained)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};

    ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);   /// retained
    const uint64_t invalidations_before = ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheInvalidations];
    access.dropRef(key);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheInvalidations] - invalidations_before, 1u);
    EXPECT_EQ(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);   /// absent: nullptr, never retained

    /// Re-publish under the SAME ref name: immediately visible, no stale absence remembered.
    publishPart(store, ns, "part_1", {inlineEntry("f", "y")});
    auto view = access.getView(key, Cas::Freshness::CachedForLoad);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->inlineBytes("f"), std::optional<String>("y"));
}

/// `getView` reports a resolve only when the access does real resolve work: a warm `CachedForLoad` hit whose
/// retained view already matches the fresh resolve serves the call with no new information, so it reports
/// nothing. `resolveRef` itself defers the report on this call path (`ResolveAudit::Deferred`,
/// `CachedPartFolderAccess::resolve`), and `getView` reports on every OTHER path: cold builds and `ForceFresh`.
TEST(CASPartFolderAccess, GetViewReportsAResolveOnlyOnRealResolveWork)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    publishPart(store, ns, "part_1", {inlineEntry("checksums.txt", "cs")});
    const Cas::PartRefKey key{ns, "part_1"};

    /// Heap-owned, not a plain local: the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto reported = std::make_shared<std::atomic<size_t>>(0);
    store->setRefResolveHookForTest([reported](const Cas::RootNamespace &, const String &) { ++*reported; });
    Cas::CachedPartFolderAccess access(store, cacheOn());   /// retention on

    /// Cold CachedForLoad build: real resolve work -> exactly one report.
    ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);
    EXPECT_EQ(reported->load(), 1u);

    /// Warm hit: the retained view still matches the fresh resolve, so this call serves the SAME
    /// manifest with no new information and must add none.
    ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);
    EXPECT_EQ(reported->load(), 1u) << "a warm view-cache hit must not report a resolve";

    /// ForceFresh always bypasses the retained view, so this is real resolve work again -> +1.
    ASSERT_NE(access.getView(key, Cas::Freshness::ForceFresh), nullptr);
    EXPECT_EQ(reported->load(), 2u);

    store->setRefResolveHookForTest(nullptr);
}

TEST(CASPartFolderAccess, OversizedViewServedNotRetained)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    /// max_entry_bytes = 1: every real view (>= the 256-byte fixed overhead alone) is oversized.
    Cas::CachedPartFolderAccess access(store,
        Cas::CachedPartFolderAccess::CacheParams{
            .cache_bytes = 64ULL << 20, .max_entries = 10000, .max_entry_bytes = 1,
            .explain_enabled = true});
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);

    const uint64_t bypasses_before = ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheOversizedBypasses];
    auto view1 = access.getView(key, Cas::Freshness::CachedForLoad);
    ASSERT_NE(view1, nullptr);
    EXPECT_FALSE(access.explain(key).retained);
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::OversizedBypass);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheOversizedBypasses] - bypasses_before, 1u);

    backend->resetCounts();
    auto view2 = access.getView(key, Cas::Freshness::CachedForLoad);
    ASSERT_NE(view2, nullptr);
    /// Not retained: every call rebuilds the view (a new view object over the SAME shared decode) and
    /// records the bypass again; the rebuild costs no manifest request because the decode is cached.
    EXPECT_NE(view1.get(), view2.get());
    EXPECT_EQ(view1->manifest().get(), view2->manifest().get());
    EXPECT_EQ(access.explain(key).last_decision,
              Cas::CachedPartFolderAccess::LastDecision::OversizedBypass);
    EXPECT_EQ(backend->getCount(manifest_key), 0u);
    EXPECT_EQ(backend->headCount(manifest_key), 0u);
    EXPECT_FALSE(access.explain(key).retained);
}

TEST(CASPartFolderAccess, DisabledModeKeepsBaseline)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    /// CacheParams{} (cache_bytes == 0): the explicit disable switch, same as the single-arg ctor.
    Cas::CachedPartFolderAccess access(store, Cas::CachedPartFolderAccess::CacheParams{});
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("checksums.txt", "cs")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);

    backend->resetCounts();
    constexpr int n = 5;
    for (int i = 0; i < n; ++i)
        ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);

    /// bytes=0 restores the no-retention call graph: one body GET, then the decode cache serves every
    /// rebuild with no manifest request.
    EXPECT_EQ(backend->getCount(manifest_key), 1u);
    EXPECT_EQ(backend->headCount(manifest_key), 0u);
    EXPECT_FALSE(access.explain(key).retained);
}

TEST(CASPartFolderAccess, SingleFlightColdBuild)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);

    backend->resetCounts();
    constexpr int k = 8;
    std::latch start_gate(k);
    std::vector<std::thread> threads;
    std::vector<std::shared_ptr<const Cas::PartFolderView>> results(k);
    for (int i = 0; i < k; ++i)
        threads.emplace_back([&, i]
        {
            start_gate.arrive_and_wait();
            results[i] = access.getView(key, Cas::Freshness::CachedForLoad);
        });
    for (auto & t : threads)
        t.join();

    for (const auto & r : results)
        EXPECT_NE(r, nullptr);
    EXPECT_EQ(backend->getCount(manifest_key), 1u);   /// single-flight: ONE body GET for the burst
}

namespace
{

/// A pool whose manifest decode cache is off, so every view build reaches the manifest GET.
Cas::PoolPtr openPoolWithoutDecodeCache(Cas::BackendPtr backend)
{
    return Cas::Pool::open(backend,
        Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test", .manifest_decode_cache_bytes = 0});
}

}

TEST(CASPartFolderAccess, AColdViewBuildFailsAtOnceOnTheQueryMemoryLimit)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolWithoutDecodeCache(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);
    backend->resetCounts();
    backend->failNextReadWith(manifest_key, std::make_exception_ptr(
        Exception(ErrorCodes::MEMORY_LIMIT_EXCEEDED, "Query memory limit exceeded: would use 1.22 MiB")));

    const String message = messageOf(ErrorCodes::MEMORY_LIMIT_EXCEEDED, [&]
    {
        (void)access.getView(key, Cas::Freshness::CachedForLoad);
    });

    EXPECT_EQ(message, "Query memory limit exceeded: would use 1.22 MiB");
    EXPECT_EQ(backend->getCount(manifest_key), 1u);
    ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);   /// nothing failed was cached
    EXPECT_EQ(backend->getCount(manifest_key), 2u);
}

/// Opting in must not turn off the transport retries of the same GET.
TEST(CASPartFolderAccess, AColdViewBuildStillReissuesATransportFault)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolWithoutDecodeCache(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);
    backend->resetCounts();
    backend->failNextReadWith(manifest_key, std::make_exception_ptr(Poco::TimeoutException("the read timed out")));

    ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);

    EXPECT_EQ(backend->getCount(manifest_key), 2u);
}

/// Only the cold `CachedForLoad` build opts in; the fresh modes serve write-side callers.
TEST(CASPartFolderAccess, AFreshViewBuildStillReissuesTheQueryMemoryLimit)
{
    for (const auto freshness : {Cas::Freshness::ForceFresh, Cas::Freshness::StrictValidate})
    {
        auto backend = std::make_shared<CountingBackend>();
        auto store = openPoolWithoutDecodeCache(backend);
        const Cas::Layout layout("p");
        const Cas::RootNamespace ns{"srv/t1"};
        Cas::CachedPartFolderAccess access(store);   /// retention off: every mode reaches the reader
        const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
        const Cas::PartRefKey key{ns, "part_1"};
        const String manifest_key = layout.manifestKey(id);
        backend->resetCounts();
        backend->failNextReadWith(manifest_key, std::make_exception_ptr(
            Exception(ErrorCodes::MEMORY_LIMIT_EXCEEDED, "Query memory limit exceeded")));

        ASSERT_NE(access.getView(key, freshness), nullptr);

        EXPECT_EQ(backend->getCount(manifest_key), 2u);
    }
}

namespace
{

/// Holds the first GET of `park_key` until the test releases it, so a second reader can join the build.
class ParkFirstReadBackend final : public CountingBackend
{
public:
    String park_key;
    std::promise<void> parked;
    std::shared_future<void> release;

    std::optional<Cas::Backend::Raw> read(const String & key, Cas::TransportAccess & access) override
    {
        if (key == park_key && !park_taken.exchange(true))
        {
            parked.set_value();
            release.wait();
        }
        return CountingBackend::read(key, access);
    }

private:
    std::atomic<bool> park_taken{false};
};

struct ReaderOutcome
{
    std::shared_ptr<const Cas::PartFolderView> view;
    int code = 0;
    String message;
};

ReaderOutcome readColdView(const Cas::CachedPartFolderAccess & access, const Cas::PartRefKey & key)
{
    try
    {
        return {access.getView(key, Cas::Freshness::CachedForLoad), 0, {}};
    }
    catch (const Exception & e)
    {
        return {nullptr, e.code(), e.message()};
    }
}

/// Bounds every rendezvous below, so a regression fails the test instead of hanging the binary.
constexpr auto kRendezvousTimeout = std::chrono::minutes(1);

struct LeaderAndFollower
{
    ReaderOutcome leader;
    ReaderOutcome follower;
    bool leader_parked = false;
    bool follower_arrived = false;
    bool follower_joined = false;
};

/// Readers that run inside a registered query. An empty function leaves that reader outside any query.
struct ReaderQueries
{
    /// Runs while the leader is parked, with the leader's query.
    std::function<void(Cas::tests::CasKillableQuery &)> leader_parked;
    /// Runs on the follower's thread, with the follower's query, before it reads.
    std::function<void(Cas::tests::CasKillableQuery &)> follower_before_read;
};

/// Runs `read` on the current raw thread, inside a registered query when `in_query` is set.
ReaderOutcome readInQuery(bool in_query, const std::function<void(Cas::tests::CasKillableQuery &)> & with_query,
                          const std::function<ReaderOutcome()> & read)
{
    if (!in_query)
        return read();
    ThreadStatus thread_status;
    Cas::tests::CasKillableQuery query(getContext().context);
    with_query(query);
    return read();
}

/// One reader leads the cold build of `key` and is held in its manifest GET; `while_parked` runs, then a
/// second reader starts and the GET is released once that reader has joined the build or returned.
LeaderAndFollower leaderAndFollower(
    ParkFirstReadBackend & backend, Cas::CachedPartFolderAccess & access, const Cas::PartRefKey & key,
    const std::function<void()> & while_parked = {}, const ReaderQueries & queries = {})
{
    std::promise<void> release;
    backend.release = release.get_future().share();
    std::promise<void> arrived;
    std::atomic<bool> arrived_once{false};
    std::atomic<bool> joined{false};
    const auto arrive = [&]
    {
        if (!arrived_once.exchange(true))
            arrived.set_value();
    };
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::FollowerJoined, [&]
    {
        joined = true;
        arrive();
    });

    LeaderAndFollower run;
    std::optional<std::thread> leader_thread;
    std::optional<std::thread> follower_thread;
    bool finished = false;
    const auto finish = [&]
    {
        if (finished)
            return;
        finished = true;
        release.set_value();
        if (leader_thread)
            leader_thread->join();
        if (follower_thread)
            follower_thread->join();
        access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::FollowerJoined, nullptr);
    };
    SCOPE_EXIT({ finish(); });

    /// Published by the leader's thread before its read parks; used only while it is parked.
    Cas::tests::CasKillableQuery * leader_query = nullptr;
    leader_thread.emplace([&]
    {
        run.leader = readInQuery(bool(queries.leader_parked), [&](Cas::tests::CasKillableQuery & query) { leader_query = &query; },
                                 [&] { return readColdView(access, key); });
    });
    run.leader_parked = backend.parked.get_future().wait_for(kRendezvousTimeout) == std::future_status::ready;
    if (run.leader_parked)
    {
        if (while_parked)
            while_parked();
        if (queries.leader_parked)
            queries.leader_parked(*leader_query);
        follower_thread.emplace([&]
        {
            run.follower = readInQuery(bool(queries.follower_before_read), queries.follower_before_read,
                                       [&] { return readColdView(access, key); });
            arrive();
        });
        run.follower_arrived = arrived.get_future().wait_for(kRendezvousTimeout) == std::future_status::ready;
    }
    finish();
    run.follower_joined = joined;
    return run;
}

}

/// A query waiting for another query's build of the same part must not inherit that query's memory limit.
TEST(CASPartFolderAccess, AFollowerRebuildsAColdViewAfterTheLeadersMemoryLimit)
{
    auto backend = std::make_shared<ParkFirstReadBackend>();
    auto store = openPoolWithoutDecodeCache(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);
    backend->resetCounts();
    backend->park_key = manifest_key;
    backend->failNextReadWith(manifest_key, std::make_exception_ptr(
        Exception(ErrorCodes::MEMORY_LIMIT_EXCEEDED, "Query memory limit exceeded: the leader's")));

    const auto [leader, follower, leader_parked, follower_arrived, follower_joined] = leaderAndFollower(*backend, access, key);
    ASSERT_TRUE(leader_parked && follower_arrived && follower_joined);

    EXPECT_EQ(leader.code, ErrorCodes::MEMORY_LIMIT_EXCEEDED);
    EXPECT_EQ(leader.message, "Query memory limit exceeded: the leader's");
    EXPECT_EQ(follower.code, 0) << follower.message;
    EXPECT_NE(follower.view, nullptr);
    EXPECT_EQ(backend->getCount(manifest_key), 2u);
}

/// Every other failure of the leader is the follower's outcome too, with no read of its own.
TEST(CASPartFolderAccess, AFollowerSharesALeadersFailureOtherThanTheMemoryLimit)
{
    auto backend = std::make_shared<ParkFirstReadBackend>();
    auto store = openPoolWithoutDecodeCache(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);
    backend->resetCounts();
    backend->park_key = manifest_key;
    backend->failNextReadWith(manifest_key, std::make_exception_ptr(
        Exception(ErrorCodes::CORRUPTED_DATA, "the manifest body is damaged")));

    const auto [leader, follower, leader_parked, follower_arrived, follower_joined] = leaderAndFollower(*backend, access, key);
    ASSERT_TRUE(leader_parked && follower_arrived && follower_joined);

    EXPECT_EQ(leader.code, ErrorCodes::CORRUPTED_DATA);
    EXPECT_EQ(follower.code, ErrorCodes::CORRUPTED_DATA);
    EXPECT_EQ(follower.message, "the manifest body is damaged");
    EXPECT_EQ(backend->getCount(manifest_key), 1u);
}

/// The follower's own build is final: its own memory limit is reported, after exactly one read of its own.
TEST(CASPartFolderAccess, AFollowersOwnMemoryLimitIsFinal)
{
    auto backend = std::make_shared<ParkFirstReadBackend>();
    auto store = openPoolWithoutDecodeCache(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);
    backend->resetCounts();
    backend->park_key = manifest_key;
    backend->failNextReadWith(manifest_key, std::make_exception_ptr(
        Exception(ErrorCodes::MEMORY_LIMIT_EXCEEDED, "Query memory limit exceeded: the leader's")));
    backend->failNextReadWith(manifest_key, std::make_exception_ptr(
        Exception(ErrorCodes::MEMORY_LIMIT_EXCEEDED, "Query memory limit exceeded: the follower's")));

    const auto [leader, follower, leader_parked, follower_arrived, follower_joined] = leaderAndFollower(*backend, access, key);
    ASSERT_TRUE(leader_parked && follower_arrived && follower_joined);

    EXPECT_EQ(leader.message, "Query memory limit exceeded: the leader's");
    EXPECT_EQ(follower.code, ErrorCodes::MEMORY_LIMIT_EXCEEDED);
    EXPECT_EQ(follower.message, "Query memory limit exceeded: the follower's");
    EXPECT_EQ(backend->getCount(manifest_key), 2u);
}

namespace
{

struct ColdBuildFixture
{
    std::shared_ptr<ParkFirstReadBackend> backend = std::make_shared<ParkFirstReadBackend>();
    Cas::PoolPtr store = openPoolWithoutDecodeCache(std::make_shared<Cas::tests::CasClientLikeBackend>(backend));
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access{store, cacheOn()};
    const Cas::ManifestId id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = Cas::Layout("p").manifestKey(id);

    ColdBuildFixture()
    {
        backend->resetCounts();
        backend->park_key = manifest_key;
    }
};

}

/// A leader whose query stopped hands its followers no verdict of its own: a live follower rebuilds the
/// same manifest, and the leader reports its own stop.
TEST(CASPartFolderAccess, StoppedLeaderLetsLiveFollowerRebuild)
{
    struct Arm
    {
        const char * name;
        std::exception_ptr cause;
        int code;
    };
    for (const auto & arm : {Arm{"kill", nullptr, ErrorCodes::QUERY_WAS_CANCELLED},
                             Arm{"timeout", std::make_exception_ptr(Exception(ErrorCodes::TIMEOUT_EXCEEDED, "the query timed out")),
                                 ErrorCodes::TIMEOUT_EXCEEDED}})
    {
        SCOPED_TRACE(arm.name);
        ColdBuildFixture fx;
        fx.backend->failNextReadWith(fx.manifest_key, std::make_exception_ptr(Poco::TimeoutException("the manifest read timed out")));

        ReaderQueries queries;
        queries.leader_parked = [&](Cas::tests::CasKillableQuery & query) { query.kill(arm.cause); };
        const auto run = leaderAndFollower(*fx.backend, fx.access, fx.key, {}, queries);
        ASSERT_TRUE(run.leader_parked && run.follower_arrived && run.follower_joined);

        EXPECT_EQ(run.leader.code, arm.code) << run.leader.message;
        EXPECT_EQ(run.leader.view, nullptr);
        EXPECT_EQ(run.follower.code, 0) << run.follower.message;
        ASSERT_NE(run.follower.view, nullptr);
        EXPECT_EQ(run.follower.view->manifestId(), fx.id) << "the follower rebuilt the same manifest";
        EXPECT_EQ(fx.backend->getCount(fx.manifest_key), 2u) << "the leader's failed read and the follower's rebuild";
    }
}

/// A follower takes a successful shared build even when its own query was killed: a read-only follower
/// has no owner check.
TEST(CASPartFolderAccess, KilledReaderConsumesSuccessfulSharedBuild)
{
    ColdBuildFixture fx;

    ReaderQueries queries;
    queries.follower_before_read = [](Cas::tests::CasKillableQuery & query) { query.kill(); };
    const auto run = leaderAndFollower(*fx.backend, fx.access, fx.key, {}, queries);
    ASSERT_TRUE(run.leader_parked && run.follower_arrived && run.follower_joined);

    EXPECT_EQ(run.leader.code, 0) << run.leader.message;
    EXPECT_EQ(run.follower.code, 0) << run.follower.message;
    ASSERT_NE(run.follower.view, nullptr);
    EXPECT_EQ(run.follower.view, run.leader.view) << "the follower consumed the leader's build";
    EXPECT_EQ(fx.backend->getCount(fx.manifest_key), 1u);
}

/// A live leader's transport timeout is the leader's to reissue; its follower does not take the build over.
TEST(CASPartFolderAccess, LiveLeadersTransportTimeoutIsNotFollowerTakeover)
{
    ColdBuildFixture fx;
    fx.backend->failNextReadWith(fx.manifest_key, std::make_exception_ptr(
        Exception(ErrorCodes::TIMEOUT_EXCEEDED, "the manifest read timed out")));

    const auto run = leaderAndFollower(*fx.backend, fx.access, fx.key);
    ASSERT_TRUE(run.leader_parked && run.follower_arrived && run.follower_joined);

    EXPECT_EQ(run.leader.code, 0) << run.leader.message;
    ASSERT_NE(run.leader.view, nullptr);
    EXPECT_EQ(run.follower.view, run.leader.view) << "the follower consumed the leader's reissued build";
    EXPECT_EQ(fx.backend->getCount(fx.manifest_key), 2u) << "both reads were the leader's";
}

namespace
{

/// `dropRefIfPresent` on a raw thread whose query was killed with a stored `FILE_DOESNT_EXIST`.
int dropRefIfPresentWithStoredMiss(Cas::CachedPartFolderAccess & access, const Cas::PartRefKey & key)
{
    int code = 0;
    std::thread dropper([&]
    {
        ThreadStatus thread_status;
        Cas::tests::CasKillableQuery query(getContext().context);
        query.kill(std::make_exception_ptr(Exception(ErrorCodes::FILE_DOESNT_EXIST, "the query's stored cause")));
        try
        {
            access.dropRefIfPresent(key);
        }
        catch (const Exception & e)
        {
            code = e.code();
        }
    });
    dropper.join();
    return code;
}

}

/// A stopped owner's stored `FILE_DOESNT_EXIST` is not "the ref raced away": on an unsuccessful read of a cold
/// table, which the client-like backend answers with the stored cause, `dropRefIfPresent` throws it and the ref
/// stays live.
TEST(CASPartFolderAccess, StoppedOwnersStoredMissOnAColdTableKeepsTheRefLive)
{
    const Cas::RootNamespace ns{"srv/t1"};
    const Cas::PartRefKey key{ns, "part_1"};
    auto backend = std::make_shared<CountingBackend>();
    auto client_like = std::make_shared<Cas::tests::CasClientLikeBackend>(backend);
    publishPart(openPoolForTest(client_like), ns, "part_1", {inlineEntry("f", "x")});
    auto store = openPoolForTest(client_like);
    Cas::CachedPartFolderAccess access(store);
    ASSERT_FALSE(store->refTableRecoveredForTest(ns));

    EXPECT_EQ(dropRefIfPresentWithStoredMiss(access, key), ErrorCodes::FILE_DOESNT_EXIST);
    EXPECT_FALSE(store->refTableRecoveredForTest(ns)) << "the verdict came from the cold table's read";
    EXPECT_TRUE(access.existsRef(key, Cas::Freshness::ForceFresh)) << "the ref stays live";
}

/// On a warm table every request succeeds, so a killed query's drop is sent and lands.
TEST(CASPartFolderAccess, KilledQuerysDropOnAWarmTableLands)
{
    const Cas::RootNamespace ns{"srv/t1"};
    const Cas::PartRefKey key{ns, "part_1"};
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(std::make_shared<Cas::tests::CasClientLikeBackend>(backend));
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "part_1", {inlineEntry("f", "x")});

    EXPECT_EQ(dropRefIfPresentWithStoredMiss(access, key), 0) << "a healthy drop of a killed query is sent";
    EXPECT_FALSE(access.existsRef(key, Cas::Freshness::ForceFresh)) << "the drop landed";
}

/// A reader that resolved a newer manifest of the same ref must not receive the build of the older one.
TEST(CASPartFolderAccess, ReadersOfDifferentManifestsOfOneRefDoNotShareABuild)
{
    auto backend = std::make_shared<ParkFirstReadBackend>();
    auto store = openPoolWithoutDecodeCache(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto old_id = publishPart(store, ns, "part_1", {inlineEntry("f", "old")});
    const Cas::PartRefKey key{ns, "part_1"};
    backend->park_key = layout.manifestKey(old_id);
    std::optional<Cas::ManifestId> new_id;

    const auto run = leaderAndFollower(*backend, access, key, [&]
    {
        access.repointRef(key, {inlineEntry("f", "new")}, Cas::ProvenanceOp::Other, old_id.ref);
        new_id = access.resolve(key, Cas::Freshness::ForceFresh)->manifest_id;
    });

    ASSERT_TRUE(run.leader_parked);
    ASSERT_TRUE(run.follower_arrived);
    ASSERT_TRUE(new_id);
    ASSERT_NE(*new_id, old_id);
    ASSERT_NE(run.leader.view, nullptr) << run.leader.message;
    ASSERT_NE(run.follower.view, nullptr) << run.follower.message;
    EXPECT_EQ(run.leader.view->manifestId(), old_id);
    EXPECT_EQ(run.follower.view->manifestId(), *new_id);
    EXPECT_FALSE(run.follower_joined);
}

/// A follower that wakes after another follower's rebuild has been retained takes that view without a read.
TEST(CASPartFolderAccess, ALateFollowerTakesTheViewAnotherFollowerRebuilt)
{
    auto backend = std::make_shared<ParkFirstReadBackend>();
    auto store = openPoolWithoutDecodeCache(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);
    backend->resetCounts();
    backend->park_key = manifest_key;
    backend->failNextReadWith(manifest_key, std::make_exception_ptr(
        Exception(ErrorCodes::MEMORY_LIMIT_EXCEEDED, "Query memory limit exceeded: the leader's")));
    std::promise<void> release;
    backend->release = release.get_future().share();

    /// The first follower to join rebuilds; the second waits in its join until the first has returned.
    std::promise<void> first_joined;
    std::promise<void> second_joined;
    std::promise<void> first_done;
    std::shared_future<void> first_done_future = first_done.get_future().share();
    std::atomic<int> joins{0};
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::FollowerJoined, [&]
    {
        const int join = ++joins;
        if (join == 1)
            first_joined.set_value();
        else if (join == 2)
        {
            second_joined.set_value();
            first_done_future.wait_for(kRendezvousTimeout);
        }
    });
    SCOPE_EXIT({ access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::FollowerJoined, nullptr); });

    ReaderOutcome leader;
    ReaderOutcome first;
    ReaderOutcome second;
    std::thread leader_thread([&] { leader = readColdView(access, key); });
    const bool leader_parked = backend->parked.get_future().wait_for(kRendezvousTimeout) == std::future_status::ready;
    std::thread first_thread([&] { first = readColdView(access, key); });
    const bool first_arrived = first_joined.get_future().wait_for(kRendezvousTimeout) == std::future_status::ready;
    std::thread second_thread([&] { second = readColdView(access, key); });
    const bool second_arrived = second_joined.get_future().wait_for(kRendezvousTimeout) == std::future_status::ready;
    release.set_value();
    leader_thread.join();
    first_thread.join();
    const size_t reads_before_second_resumes = backend->getCount(manifest_key);
    first_done.set_value();
    second_thread.join();

    ASSERT_TRUE(leader_parked && first_arrived && second_arrived);
    EXPECT_EQ(leader.code, ErrorCodes::MEMORY_LIMIT_EXCEEDED);
    ASSERT_NE(first.view, nullptr) << first.message;
    ASSERT_NE(second.view, nullptr) << second.message;
    EXPECT_EQ(reads_before_second_resumes, 2u);
    EXPECT_EQ(backend->getCount(manifest_key), 2u) << "the late follower read the manifest again";
    EXPECT_EQ(second.view, first.view);
}

/// Followers of one failed cold build each rethrow their own copy of the leader's failure, of the same type, code and
/// message: callers annotate what they catch, and two query threads must not append to one message.
TEST(CASPartFolderAccess, FollowersOfAFailedBuildRethrowTheirOwnCopy)
{
    auto backend = std::make_shared<ParkFirstReadBackend>();
    auto store = openPoolWithoutDecodeCache(backend);
    const Cas::Layout layout("p");
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const auto id = publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    const Cas::PartRefKey key{ns, "part_1"};
    const String manifest_key = layout.manifestKey(id);
    backend->park_key = manifest_key;
    backend->failNextReadWith(manifest_key, std::make_exception_ptr(
        Exception(ErrorCodes::CORRUPTED_DATA, "the leader's read failed")));
    std::promise<void> release;
    backend->release = release.get_future().share();

    std::atomic<int> joins{0};
    std::promise<void> both_joined;
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::FollowerJoined, [&]
    {
        if (++joins == 2)
            both_joined.set_value();
    });
    SCOPE_EXIT({ access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::FollowerJoined, nullptr); });

    const auto cold_read = [&](std::exception_ptr & failure)
    {
        try
        {
            (void)access.getView(key, Cas::Freshness::CachedForLoad);
        }
        catch (...)
        {
            failure = std::current_exception();
        }
    };
    std::exception_ptr leader_failure;
    std::exception_ptr first_failure;
    std::exception_ptr second_failure;
    std::thread leader_thread([&] { cold_read(leader_failure); });
    const bool leader_parked = backend->parked.get_future().wait_for(kRendezvousTimeout) == std::future_status::ready;
    std::thread first_thread([&] { cold_read(first_failure); });
    std::thread second_thread([&] { cold_read(second_failure); });
    const bool followers_joined = both_joined.get_future().wait_for(kRendezvousTimeout) == std::future_status::ready;
    release.set_value();
    leader_thread.join();
    first_thread.join();
    second_thread.join();
    ASSERT_TRUE(leader_parked && followers_joined);

    const auto object_of = [](const std::exception_ptr & failure) -> Exception *
    {
        if (!failure)
            return nullptr;
        try
        {
            std::rethrow_exception(failure);
        }
        catch (Exception & e)
        {
            return &e;
        }
        catch (...)
        {
            return nullptr;
        }
    };
    Exception * leader = object_of(leader_failure);
    Exception * first = object_of(first_failure);
    Exception * second = object_of(second_failure);
    ASSERT_TRUE(leader && first && second);
    EXPECT_NE(first, second) << "two followers hold one exception object";
    EXPECT_NE(first, leader);
    EXPECT_NE(second, leader);
    for (const Exception * follower : {first, second})
    {
        EXPECT_EQ(follower->code(), ErrorCodes::CORRUPTED_DATA);
        EXPECT_EQ(follower->message(), leader->message());
    }
    const String second_before = second->message();
    first->addMessage("annotated by the first follower");
    EXPECT_EQ(second->message(), second_before);
    EXPECT_EQ(leader->message().find("annotated"), String::npos);
}

TEST(CASPartFolderAccess, DropNamespaceErasesAllViews)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    /// Review C2: deliberately NOT pinned -- `ns` gets a REAL, random catalog incarnation from
    /// `publishPart` below, which is what this test drives production's namespace-drop/recreate
    /// terminal snapshot or retirement checkpoint at. Pinning
    /// it to the sentinel would make production's real-incarnation path untested by the one test that
    /// exercises it end-to-end (the exact gap C2 named).
    Cas::CachedPartFolderAccess access(store, cacheOn());
    publishPart(store, ns, "part_1", {inlineEntry("f", "x")});
    publishPart(store, ns, "part_2", {inlineEntry("f", "y")});
    const Cas::PartRefKey key1{ns, "part_1"};
    const Cas::PartRefKey key2{ns, "part_2"};

    ASSERT_NE(access.getView(key1, Cas::Freshness::CachedForLoad), nullptr);   /// retained
    ASSERT_NE(access.getView(key2, Cas::Freshness::CachedForLoad), nullptr);   /// retained
    EXPECT_TRUE(access.explain(key1).retained);
    EXPECT_TRUE(access.explain(key2).retained);

    const uint64_t invalidations_before = ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheInvalidations];
    access.dropNamespace(ns);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASPartFolderCacheInvalidations] - invalidations_before, 1u);

    /// dropNamespace removes the namespace via the ref-log `remove_namespace` transaction AND erases every
    /// cached view: the dropped entries must not masquerade as "retained", and no stale key1/key2 view may
    /// be served.
    EXPECT_FALSE(access.explain(key1).retained);
    EXPECT_FALSE(access.explain(key2).retained);   /// dropped too, even though never re-touched

    /// A fresh getView on the removed namespace is a COLD MISS (nullptr) -- never a stale hit on the
    /// dropped manifest. A residual retained entry would instead be served here without ever going through
    /// validate-on-hit, exactly the masquerade this guards against.
    EXPECT_EQ(access.getView(key1, Cas::Freshness::CachedForLoad), nullptr);
    EXPECT_EQ(access.getView(key2, Cas::Freshness::CachedForLoad), nullptr);

}

TEST(CASPartFolderAccess, BestEffortRollbackDropCountsAndSurvivesABackendOutage)
{
    auto backend = std::make_shared<RollbackFaultBackend>();
    auto store = openPoolForTest(backend);
    /// Both drops below give up only when their own retry window closes, so the engine's inter-attempt
    /// sleeps are paid in virtual time rather than by sleeping out the operation deadline for real.
    auto clock = Cas::tests::VirtualRetryClock::installOn(store);
    Cas::CachedPartFolderAccess access(store, cacheOn());

    const Cas::RootNamespace ns_a{"srv/ta"};
    const Cas::RootNamespace ns_b{"srv/tb"};
    publishPart(store, ns_a, "part_a", {inlineEntry("checksums.txt", "cs")});
    const Cas::ManifestId id_b = publishPart(store, ns_b, "part_b", {inlineEntry("checksums.txt", "cs")});
    const Cas::PartRefKey key_b{ns_b, "part_b"};
    ASSERT_NE(access.getView(key_b, Cas::Freshness::CachedForLoad), nullptr);
    ASSERT_TRUE(access.explain(key_b).retained);

    backend->armed = true;
    /// Sanity: with the backend armed, a real dropRef propagates (so the fault reaches the catch).
    EXPECT_ANY_THROW(store->dropRef(ns_a, "part_a"));

    using ProfileEvents::global_counters;
    const auto before = global_counters[ProfileEvents::CASRefRollbackBestEffortDropFailed];
    /// The compensating-rollback path must NOT throw (noexcept) and MUST record the swallowed failure.
    EXPECT_FALSE(access.dropRefIfMatches(key_b, id_b.ref));
    const auto after = global_counters[ProfileEvents::CASRefRollbackBestEffortDropFailed];
    EXPECT_EQ(after, before + 1);
    EXPECT_GT(clock->pauseCount(), 0u)
        << "the give-up must be the call's own retry window, reached through the injected sleep";
    EXPECT_FALSE(access.explain(key_b).retained) << "the durable state is unknown after the failure, so the view must go";

    backend->armed = false;   /// let store teardown release its lease cleanly
}

namespace
{

/// Outlives the allocation of the positive control, so the compiler cannot elide it.
[[maybe_unused]] String rollback_drop_allocation_sink;

}

/// A rollback often runs because of a memory limit, so its own allocations can fail too. The drop must neither
/// throw nor terminate, and the diagnostic must still be counted.
TEST(CASPartFolderAccess, RollbackDropUnderAMemoryLimitCountsTheFailureAndKeepsTheRef)
{
#if defined(SANITIZER)
    GTEST_SKIP() << "a sanitizer build does not charge operator new to the memory tracker";
#else
    auto store = openPoolForTest(std::make_shared<CountingBackend>());
    Cas::CachedPartFolderAccess access(store, cacheOn());
    /// Too long for the inline storage of a string: `dropRefExact` copies the name before it reaches the ledger,
    /// so the first allocation fails there and the durable ref is untouched.
    const Cas::PartRefKey key{Cas::RootNamespace{"srv/t1"}, "part_" + String(64, '1')};
    const Cas::ManifestId id = publishPart(store, key.ns, key.ref, {inlineEntry("checksums.txt", "cs")});
    ASSERT_NE(access.getView(key, Cas::Freshness::CachedForLoad), nullptr);
    ASSERT_TRUE(access.explain(key).retained);

    using ProfileEvents::global_counters;
    const auto before = global_counters[ProfileEvents::CASRefRollbackBestEffortDropFailed];
    int control_code = 0;
    bool removed = true;
    {
        const UInt64 saved_threshold = CurrentMemoryTracker::getMinAllocationSizeBytesToThrow();
        /// By default `operator new` never enforces the limit.
        CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(1);
        SCOPE_EXIT({ CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(saved_threshold); });
        std::thread limited([&]
        {
            MemoryTracker limit_tracker(&total_memory_tracker, VariableContext::Process, /*log_peak_memory_usage_in_destructor_=*/false);
            ThreadStatus thread_status;
            thread_status.memory_tracker.setParent(&limit_tracker);
            thread_status.untracked_memory_limit = 0;
            limit_tracker.setHardLimit(1);
            try
            {
                rollback_drop_allocation_sink = key.ref;
            }
            catch (const Exception & e)
            {
                control_code = e.code();
            }
            removed = access.dropRefIfMatches(key, id.ref);
            limit_tracker.setHardLimit(0);
        });
        limited.join();
    }

    ASSERT_EQ(control_code, ErrorCodes::MEMORY_LIMIT_EXCEEDED) << "premise: the limit is enforced at that size";
    EXPECT_FALSE(removed);
    EXPECT_EQ(global_counters[ProfileEvents::CASRefRollbackBestEffortDropFailed], before + 1);
    EXPECT_FALSE(access.explain(key).retained);
    EXPECT_TRUE(access.existsRef(key, Cas::Freshness::ForceFresh));
    EXPECT_TRUE(access.dropRefIfMatches(key, id.ref)) << "positive control: without the limit the same drop succeeds";
#endif
}

/// Part B review, MAJOR 3a: a promote whose ref-log append did not resolve MUST NOT be reported as
/// "nothing was committed".
///
/// `PreparedRelinkOverPartWrite::promote` maps a `NETWORK_ERROR` to `MechanismFallbackAllowed`, which
/// tells the interserver receiver to fetch the part's bytes from the same sender instead. That is sound
/// only when the promote is PROVEN not to have committed. It is not proven here: the promotion object
/// landed and only its acknowledgement was lost, so the ref below IS committed while `promote` reports
/// failure -- and a byte fetch on top of it is a sequential double publication of one logical fetch.
///
/// The transaction therefore records the distinction where it is knowable (around its own append)
/// rather than leaving it to be guessed from an error code, which cannot carry it: the SAME
/// `NETWORK_ERROR` is raised by a promote rejected before the append (proof of the negative) and by one
/// whose append never resolved.
TEST(CASPartFolderAccess, AnUnresolvedPromoteIsNotReportedAsDefinitelyNotCommitted)
{
    auto backend = std::make_shared<Cas::tests::LatchedChunkFaultBackend>();
    auto store = openPoolForTest(backend);
    auto clock = Cas::tests::VirtualRetryClock::installOn(store);
    const Cas::RootNamespace ns{"srv/t1"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const Cas::PartRefKey key{ns, "part_1"};

    auto prepared = access.prepareEntries(key, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);
    ASSERT_FALSE(prepared.commitIsUnresolved()) << "no promote has been attempted yet";

    /// The promotion's own ref-log object lands; only the acknowledgement, and the controller's
    /// verifying read, are lost. Scoped to this namespace's ref log so nothing else consumes the fault.
    /// A COUNTED fault cannot produce an unresolved outcome: the request engine settles the ambiguity
    /// by an exact read that would find the landed object and report `Committed` inside the very same
    /// call. Both legs therefore stay LATCHED for the whole call, and `VirtualRetryClock` pays the
    /// retry window in virtual time instead of real wall-clock.
    backend->fault_substr = store->layout().namespaceStreamPrefix(fixture::fixtureLife(ns)) + "_log/";
    backend->mode = Cas::tests::ChunkFaultBackend::Mode::LandedThenLost;
    backend->latched = true;
    expectThrowsCode(ErrorCodes::NETWORK_ERROR, [&] { prepared.promote(); });
    ASSERT_GT(clock->pauseCount(), 1u)
        << "one attempt cannot exhaust the retry window: the fault must have outlasted every reissue";

    EXPECT_TRUE(prepared.commitIsUnresolved())
        << "a promote whose append may have landed must not be classified as a mechanism failure -- the "
           "receiver would fetch the bytes and publish the same part a second time";

    /// The hazard itself, stated as an assertion: the promote DID commit. Any further append into this
    /// table resolves the wedge first, which is what makes the committed row visible. Disarmed
    /// COMPLETELY, because that flush must reach the store normally: a still-armed lost read would
    /// fault the wedge's own settling read, and nothing would resolve.
    backend->latched = false;
    backend->mode = Cas::tests::ChunkFaultBackend::Mode::None;
    backend->fault_count = 0;
    backend->fail_read_once_key.clear();
    access.prepareEntries({ns, "flush_driver"}, {inlineEntry("f", "two")}, Cas::ProvenanceOp::Insert).abort();
    EXPECT_TRUE(access.existsRef(key, Cas::Freshness::ForceFresh))
        << "the promotion object landed, so 'the promote failed' says nothing about the ref";
}

/// Part B review, MAJOR 3b: nothing after a durable commit may throw before the handle records it.
///
/// `promoteBuild` used to assemble its `CommitOutcome` -- two `String` copies -- and invalidate the
/// cached view AFTER the durable append and BEFORE `PreparedPartWrite::promote` set `terminal`. An
/// allocation failure in that window therefore entered the failed-promote catch with the ref already
/// committed, where the handle abandons its build and reports the promote as failed. The outcome's
/// strings are now copied BEFORE the append and the commit is recorded in an allocation-free region
/// immediately after it, so the window is empty by construction; the probe below fires just past it.
TEST(CASPartFolderAccess, APostCommitFailureLeavesTheHandleTerminal)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store, cacheOn());
    const Cas::PartRefKey key{ns, "part_1"};

    auto prepared = access.prepareEntries(key, {inlineEntry("f", "one")}, Cas::ProvenanceOp::Insert);

    /// Heap-owned, not a plain local: `setEventSink(nullptr)` below only stops FUTURE sink installs
    /// from using this closure -- it does not guarantee an already-in-flight background call is not
    /// still executing the old one -- and the Pool can outlive this stack frame regardless (a
    /// background publish holds `shared_from_this()`).
    auto seen = std::make_shared<SharedEventLog>();
    store->setEventSink([seen](const Cas::CasEvent & e)
    {
        seen->push(e);
    });

    /// `MEMORY_LIMIT_EXCEEDED` -- what a tracked allocation failure actually raises -- and deliberately
    /// not `LOGICAL_ERROR`, which aborts at construction in debug/sanitizer builds.
    access.setPostCommitProbeForTest([]
    {
        throw Exception(ErrorCodes::MEMORY_LIMIT_EXCEEDED,
            "simulated allocation failure in the post-commit work of promoteBuild");
    });
    expectThrowsCode(ErrorCodes::MEMORY_LIMIT_EXCEEDED, [&] { prepared.promote(); });
    access.setPostCommitProbeForTest(nullptr);
    store->setEventSink(nullptr);

    EXPECT_TRUE(prepared.isTerminal())
        << "the commit is durable, so the handle owes nothing";
    EXPECT_TRUE(access.existsRef(key, Cas::Freshness::ForceFresh)) << "the promote really did commit";
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());

    /// The discriminating assertion. `isTerminal` alone is not one: the old code reached the catch,
    /// abandoned an ALREADY PROMOTED build -- which succeeds, because a promoted build no longer owes a
    /// precommit removal -- and so ended up terminal too, by accident. What the abandon leaves behind is
    /// the audit trail of a publish that is reported as thrown away while its ref is committed.
    const std::vector<Cas::CasEvent> observed = seen->snapshot();
    const auto build_aborts = std::count_if(observed.begin(), observed.end(),
        [](const Cas::CasEvent & e) { return e.event_type == Cas::CasLogEventType::BuildAbort; });
    EXPECT_EQ(build_aborts, 0)
        << "a build whose promote is DURABLE was abandoned by the failed-promote catch: the handle had "
           "not yet recorded the commit when the post-commit work threw";
    EXPECT_EQ(std::count_if(observed.begin(), observed.end(),
        [](const Cas::CasEvent & e) { return e.event_type == Cas::CasLogEventType::RefPublish; }), 1);
}

/// Part B review, MAJOR 4: move ASSIGNMENT is deleted rather than implemented.
///
/// It cannot be implemented correctly. Overwriting a handle that still owes a terminal must first
/// discharge that duty, and `abandon` appends through the ref lane, so it can FAIL -- which a move
/// assignment has no way to report. The old implementation overwrote the destination's build even when
/// `abandonBuildBestEffort` returned false, permanently dropping a cleanup owner: a live-epoch precommit
/// that no sweep and no GC ever reclaims. Nothing needs the operator (the interserver relink's handle is
/// move CONSTRUCTED into place), and a contract that cannot be relied on is worse than none.
TEST(CASPartFolderAccess, PreparedPartWriteIsNotMoveAssignable)
{
    EXPECT_FALSE(std::is_move_assignable_v<Cas::PreparedPartWrite>)
        << "a move assignment cannot discharge a terminal duty that may fail to be discharged";
    EXPECT_TRUE(std::is_move_constructible_v<Cas::PreparedPartWrite>);
}

TEST(CASPartFolderAccess, MoveRefExactMovesWithoutANewManifest)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "tmp_insert_all_1_1_0", {inlineEntry("f", "v1")});
    const auto before = access.resolve({ns, "tmp_insert_all_1_1_0"}, Cas::Freshness::ForceFresh)->manifest_id;

    EXPECT_TRUE(access.moveRefExact({ns, "tmp_insert_all_1_1_0"}, {ns, "all_1_1_0"}, before.ref));
    EXPECT_FALSE(access.existsRef({ns, "tmp_insert_all_1_1_0"}, Cas::Freshness::ForceFresh));
    EXPECT_EQ(access.resolve({ns, "all_1_1_0"}, Cas::Freshness::ForceFresh)->manifest_id, before) << "same manifest, no republication";
    EXPECT_FALSE(access.moveRefExact({ns, "tmp_insert_all_1_1_0"}, {ns, "all_1_1_0"}, before.ref)) << "replay is idempotent";
}

TEST(CASPartFolderAccess, MoveRefExactRestampsPublishedAt)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "tmp_a", {inlineEntry("f", "v1")});
    const auto before = access.resolve({ns, "tmp_a"}, Cas::Freshness::ForceFresh);
    ASSERT_TRUE(before);
    const uint64_t published_before = before->published_at_ms;
    /// The stamp has millisecond resolution; make the move strictly later.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_TRUE(access.moveRefExact({ns, "tmp_a"}, {ns, "a"}, before->manifest_id.ref));
    const auto after = access.resolve({ns, "a"}, Cas::Freshness::ForceFresh);
    ASSERT_TRUE(after);
    EXPECT_GT(after->published_at_ms, published_before);
    EXPECT_EQ(after->manifest_id, before->manifest_id);
}

TEST(CASPartFolderAccess, MoveRefExactAbortsOnRepointedSourceAndOccupiedDestination)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "v1")});
    const auto m1 = access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref;

    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeMoveAppend, [&] { access.repointRef({ns, "src"}, {inlineEntry("f", "v2")}, Cas::ProvenanceOp::Other, m1); });
    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.moveRefExact({ns, "src"}, {ns, "dst"}, m1); });
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeMoveAppend, nullptr);
    EXPECT_EQ(access.getView({ns, "src"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("v2"));
    EXPECT_FALSE(access.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh));

    const auto m2 = access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    publishPart(store, ns, "dst", {inlineEntry("f", "other")});
    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.moveRefExact({ns, "src"}, {ns, "dst"}, m2); });
    EXPECT_TRUE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
}

/// A cross-namespace rename (`MOVE PARTITION TO TABLE`) republishes: the facade never asks for a Move there.
TEST(CASPartFolderAccess, RenameCommittedRefRepublishesAcrossNamespaces)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    const Cas::RootNamespace other{"srv/t2"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "v1")});
    ASSERT_TRUE(access.renameCommittedRef({ns, "src"}, {other, "dst"}).has_value());
    EXPECT_FALSE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
    EXPECT_EQ(access.getView({other, "dst"}, Cas::Freshness::ForceFresh)->inlineBytes("f"), std::optional<String>("v1"));
    EXPECT_FALSE(access.renameCommittedRef({ns, "src"}, {other, "dst"}).has_value()) << "an absent source renames nothing";
}

TEST(CASPartFolderAccess, RenameCommittedRefConflictsWhenSourceNamesAnotherManifest)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "v1")});
    publishPart(store, ns, "other", {inlineEntry("f", "v2")});
    const auto m_src = access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    const auto m_other = access.resolve({ns, "other"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    /// The caller read `other`'s manifest for `src`: a concurrent repoint happened in between.
    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.renameCommittedRef({ns, "src"}, {ns, "dst"}, m_other); });
    EXPECT_TRUE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
    EXPECT_FALSE(access.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh));
    /// With the manifest the source really names the rename is one Move and returns that manifest.
    const auto renamed = access.renameCommittedRef({ns, "src"}, {ns, "dst"}, m_src);
    ASSERT_TRUE(renamed.has_value());
    EXPECT_TRUE(renamed->destination == m_src);
}

TEST(CASPartFolderAccess, MoveRefExactAbortsOnDestinationPrecommit)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "v1")});
    const auto m = access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    auto prepared = access.prepareEntries({ns, "dst"}, {inlineEntry("f", "other")}, Cas::ProvenanceOp::Other);   /// live precommit under dst
    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.moveRefExact({ns, "src"}, {ns, "dst"}, m); });
    prepared.abort();
    EXPECT_TRUE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
}

/// The audit event is emitted after the Move or drop landed; a sink that throws loses the row, never the mutation.
TEST(CASPartFolderAccess, AuditSinkFailureDoesNotFailTheDurableMoveOrDrop)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "v1")});
    const auto m = access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    std::vector<Cas::CasLogEventType> seen;
    store->setEventSink([&](Cas::CasEvent e)
    {
        seen.push_back(e.event_type);
        throw std::runtime_error("audit sink is down");
    });

    EXPECT_TRUE(access.moveRefExact({ns, "src"}, {ns, "dst"}, m));
    EXPECT_FALSE(access.existsRef({ns, "src"}, Cas::Freshness::ForceFresh));
    EXPECT_TRUE(access.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh));
    EXPECT_EQ(access.dropRefExact({ns, "dst"}, m), Cas::Removal::Removed);
    EXPECT_FALSE(access.existsRef({ns, "dst"}, Cas::Freshness::ForceFresh));
    EXPECT_EQ(std::ranges::count(seen, Cas::CasLogEventType::RefMove), 1) << "the move's audit event reached the sink";
    EXPECT_EQ(std::ranges::count(seen, Cas::CasLogEventType::RefDrop), 1) << "the drop's audit event reached the sink";
    store->setEventSink(nullptr);
}

TEST(CASPartFolderAccess, MoveAndDropWriteTypedRowsWithTheirLogRecords)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "v1")});
    const auto m = access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    auto seen = std::make_shared<SharedEventLog>();
    store->setEventSink([seen](Cas::CasEvent e) { seen->push(std::move(e)); });
    SCOPE_EXIT({ store->setEventSink(nullptr); });

    ASSERT_TRUE(access.moveRefExact({ns, "src"}, {ns, "dst"}, m));
    ASSERT_EQ(access.dropRefExact({ns, "dst"}, m), Cas::Removal::Removed);
    EXPECT_EQ(access.dropRefExact({ns, "dst"}, m), Cas::Removal::Gone);

    const auto moves = seen->typed(Cas::CasLogEventType::RefMove);
    ASSERT_EQ(moves.size(), 1u);
    EXPECT_EQ(moves[0].status, Cas::CasEventStatus::Ok);
    EXPECT_EQ(moves[0].reason, Cas::CasReasonCode::None);
    EXPECT_EQ(moves[0].namespace_, ns.string());
    EXPECT_EQ(moves[0].ref_name, "dst");
    EXPECT_EQ(moves[0].old_ref_name, "src");
    EXPECT_EQ(moves[0].manifest_id, Cas::manifestRefDebugString(m));
    EXPECT_EQ(moves[0].attempts, std::optional<UInt64>(1));
    const auto move_log_id = Cas::parseRefTxnId(moves[0].ref_log_id);
    ASSERT_TRUE(move_log_id.has_value()) << moves[0].ref_log_id;

    const auto drops = seen->typed(Cas::CasLogEventType::RefDrop);
    ASSERT_EQ(drops.size(), 1u) << "a drop that found nothing writes no row";
    EXPECT_EQ(drops[0].status, Cas::CasEventStatus::Ok);
    EXPECT_EQ(drops[0].reason, Cas::CasReasonCode::None);
    EXPECT_EQ(drops[0].namespace_, ns.string());
    EXPECT_EQ(drops[0].ref_name, "dst");
    EXPECT_EQ(drops[0].manifest_id, Cas::manifestRefDebugString(m));
    EXPECT_EQ(drops[0].attempts, std::optional<UInt64>(1));
    const auto drop_log_id = Cas::parseRefTxnId(drops[0].ref_log_id);
    ASSERT_TRUE(drop_log_id.has_value()) << drops[0].ref_log_id;
    EXPECT_GT(*drop_log_id, *move_log_id);
}

TEST(CASPartFolderAccess, SecondMoveFailureLeavesFirstMoved)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "tmp_a", {inlineEntry("f", "a")});
    publishPart(store, ns, "tmp_b", {inlineEntry("f", "b")});
    const auto ma = access.resolve({ns, "tmp_a"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    const auto mb = access.resolve({ns, "tmp_b"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
    EXPECT_TRUE(access.moveRefExact({ns, "tmp_a"}, {ns, "a"}, ma));
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeMoveAppend, [&] { access.repointRef({ns, "tmp_b"}, {inlineEntry("f", "b2")}, Cas::ProvenanceOp::Other, mb); });
    expectThrowsCode(DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { access.moveRefExact({ns, "tmp_b"}, {ns, "b"}, mb); });
    access.setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeMoveAppend, nullptr);
    /// Documented: a multi-part rename is atomic per part only; the first move stays.
    EXPECT_TRUE(access.existsRef({ns, "a"}, Cas::Freshness::ForceFresh));
    EXPECT_FALSE(access.existsRef({ns, "b"}, Cas::Freshness::ForceFresh));
}

TEST(CASPartFolderAccess, SnapshotAfterMoveRecoversOnlyTheDestination)
{
    auto backend = std::make_shared<CountingBackend>();
    const Cas::RootNamespace ns{"srv/t1"};
    {
        auto store = openPoolForTest(backend);
        Cas::CachedPartFolderAccess access(store);
        publishPart(store, ns, "tmp_a", {inlineEntry("f", "a")});
        const auto ma = access.resolve({ns, "tmp_a"}, Cas::Freshness::ForceFresh)->manifest_id.ref;
        EXPECT_TRUE(access.moveRefExact({ns, "tmp_a"}, {ns, "a"}, ma));
        EXPECT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
        store->waitForSnapshotPublishSettleForTest(ns);
    }
    auto reopened = openPoolForTest(backend);   /// recovery from the snapshot, not from the move log
    Cas::CachedPartFolderAccess access(reopened);
    EXPECT_TRUE(access.existsRef({ns, "a"}, Cas::Freshness::ForceFresh));
    EXPECT_FALSE(access.existsRef({ns, "tmp_a"}, Cas::Freshness::ForceFresh));
}

TEST(CASPartFolderAccess, TwoMovesFromOneSourceOneWins)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Cas::RootNamespace ns{"srv/t1"};
    Cas::CachedPartFolderAccess access(store);
    publishPart(store, ns, "src", {inlineEntry("f", "v1")});
    const auto m = access.resolve({ns, "src"}, Cas::Freshness::ForceFresh)->manifest_id.ref;

    std::latch go{2};
    std::atomic<int> ok{0};
    std::atomic<int> aborted{0};
    auto run = [&](const String & dst)
    {
        go.arrive_and_wait();
        try
        {
            if (access.moveRefExact({ns, "src"}, {ns, dst}, m)) ++ok;
        }
        catch (const DB::Exception & e)
        {
            if (e.code() == DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT) ++aborted; else throw;
        }
    };
    std::thread t1(run, "a");
    std::thread t2(run, "b");
    t1.join();
    t2.join();
    EXPECT_EQ(ok.load(), 1);
    EXPECT_EQ(aborted.load(), 1);
    EXPECT_EQ(access.existsRef({ns, "a"}, Cas::Freshness::ForceFresh) + access.existsRef({ns, "b"}, Cas::Freshness::ForceFresh), 1);
}

TEST(CASPartFolderAccess, MoveRetryAfterAmbiguousAppendIsIdempotent)
{
    auto backend = std::make_shared<Cas::tests::LatchedChunkFaultBackend>();
    auto store = openPoolForTest(backend);
    auto clock = Cas::tests::VirtualRetryClock::installOn(store);
    const Cas::RootNamespace ns{"srv/t1"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());
    Cas::CachedPartFolderAccess access(store, cacheOn());
    publishPart(store, ns, "tmp_a", {inlineEntry("f", "a")});
    const auto expected = access.resolve({ns, "tmp_a"}, Cas::Freshness::ForceFresh)->manifest_id;

    /// The move's ref-log object lands; only the acknowledgement and the verifying read are lost.
    backend->fault_substr = store->layout().namespaceStreamPrefix(fixture::fixtureLife(ns)) + "_log/";
    backend->mode = Cas::tests::ChunkFaultBackend::Mode::LandedThenLost;
    backend->latched = true;
    expectThrowsCode(ErrorCodes::NETWORK_ERROR, [&] { access.moveRefExact({ns, "tmp_a"}, {ns, "a"}, expected.ref); });

    backend->latched = false;
    backend->mode = Cas::tests::ChunkFaultBackend::Mode::None;
    backend->fault_count = 0;
    backend->fail_read_once_key.clear();
    EXPECT_FALSE(access.moveRefExact({ns, "tmp_a"}, {ns, "a"}, expected.ref)) << "the landed move is not repeated";
    EXPECT_FALSE(access.existsRef({ns, "tmp_a"}, Cas::Freshness::ForceFresh));
    EXPECT_EQ(access.resolve({ns, "a"}, Cas::Freshness::ForceFresh)->manifest_id, expected);
}

namespace
{

/// A pool whose copy-confirm poll runs on a virtual clock. `moveSlot` makes a pass answer `Unknown`: the mount
/// slot then shows a lease that is not this mount's. `on_snapshot` runs once, after the first ledger snapshot.
/// Every pause runs `on_pause`, then advances the clock.
struct CopyConfirmPollFixture
{
    std::shared_ptr<CountingBackend> backend = std::make_shared<CountingBackend>();
    std::shared_ptr<std::atomic<uint64_t>> boot_ms = std::make_shared<std::atomic<uint64_t>>(1'000'000);
    std::shared_ptr<Cas::Pool> store;
    Cas::RootNamespace ns{"srv/t1"};
    std::unique_ptr<Cas::CachedPartFolderAccess> access;
    std::optional<Cas::CopySource> source;
    uint64_t window_ms = 0;
    std::atomic<size_t> pauses{0};
    std::atomic<uint64_t> pause_advance_ms{0};
    std::function<void()> on_pause;
    std::function<void()> on_snapshot;

    CopyConfirmPollFixture()
    {
        Cas::PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
        config.boot_ms_fn = [clock = boot_ms] { return clock->load(); };
        config.mount_lease_ttl_ms = std::chrono::milliseconds(600'000);
        store = Cas::Pool::open(std::make_shared<Cas::tests::CasClientLikeBackend>(backend), std::move(config));
        access = std::make_unique<Cas::CachedPartFolderAccess>(store);
        publishPart(store, ns, "src", {inlineEntry("f", "live")});
        source = access->resolveCopySource({ns, "src"});
        window_ms = store->poolConfig().cas_request_budget.request_window_ms;
        store->setCasRetrySleepForTest([this](uint64_t ms)
        {
            ++pauses;
            if (on_pause)
                on_pause();
            boot_ms->fetch_add(ms + pause_advance_ms);
        });
        store->setConfirmAfterLedgerSnapshotHookForTest([this]
        {
            auto once = std::move(on_snapshot);
            on_snapshot = nullptr;
            if (once)
                once();
        });
    }

    ~CopyConfirmPollFixture()
    {
        store->setConfirmAfterLedgerSnapshotHookForTest(nullptr);
        store->setCasRetrySleepForTest(nullptr);
    }

    String slotKey() const { return store->layout().mountKey("test"); }

    void moveSlot()
    {
        rewriteSlot([](Cas::MountLease & lease) { lease.server_uuid += 1; });
    }

    void rewriteSlot(const std::function<void(Cas::MountLease &)> & change)
    {
        Cas::CasRequests requests = DB::Cas::tests::openRequestsForTest(*backend);
        Cas::CasOperation op = requests.admit();
        const auto current = op.read(slotKey(), Cas::Retry::standard());
        ASSERT_TRUE(current.has_value());
        Cas::MountLease lease = Cas::decodeMountLease(current->bytes);
        change(lease);
        ASSERT_TRUE(std::holds_alternative<Cas::Committed>(
            op.replace(slotKey(), Cas::encodeMountLease(lease), current->etag, Cas::Retry::standard())));
    }

    void moveSlotOnce()
    {
        on_snapshot = [this] { moveSlot(); };
    }
};

/// Runs `body` on a raw thread inside a registered query and returns the error code it threw (0 for none).
int inQueryThrownCode(const std::function<void(Cas::tests::CasKillableQuery &)> & body)
{
    int code = 0;
    std::thread worker([&]
    {
        ThreadStatus thread_status;
        Cas::tests::CasKillableQuery query(getContext().context);
        try
        {
            body(query);
        }
        catch (const Exception & e)
        {
            code = e.code();
        }
    });
    worker.join();
    return code;
}

struct StopArm
{
    const char * name;
    /// No stop at all: the outcome a stopped query must also get.
    bool live = false;
    bool background = false;
    std::exception_ptr cause;
};

std::vector<StopArm> backgroundStopArms()
{
    return {StopArm{.name = "background", .live = false, .background = true, .cause = nullptr}};
}

/// The live arm comes first: the stopped query arms compare against its outcome.
std::vector<StopArm> queryStopArms()
{
    return {StopArm{.name = "live", .live = true, .background = false, .cause = nullptr},
            StopArm{.name = "kill", .live = false, .background = false, .cause = nullptr},
            StopArm{.name = "timeout", .live = false, .background = false,
                    .cause = std::make_exception_ptr(Exception(ErrorCodes::TIMEOUT_EXCEEDED, "the query timed out"))}};
}

/// Runs `body` inside a registered query with a background owner; the `stop` it gets stops the arm's owner.
int inQueryStoppedBy(const StopArm & arm, const std::function<void(const std::function<void()> & stop)> & body)
{
    return inQueryThrownCode([&](Cas::tests::CasKillableQuery & query)
    {
        auto background_stopped = std::make_shared<std::atomic<bool>>(false);
        const auto background = backgroundOwnerStoppedBy(background_stopped);
        body([&arm, &query, background_stopped]
        {
            if (arm.live)
                return;
            if (arm.background)
                *background_stopped = true;
            else
                query.kill(arm.cause);
        });
    });
}

/// Stops each arm's owner before the first confirm pause, during it with the deadline reached, or during it with time
/// left for another pass.
void expectStopDuringConfirmPause(const std::vector<StopArm> & arms)
{
    enum class Where { BeforePause, InPauseAtDeadline, InPauseWithTimeLeft };
    for (const Where where : {Where::BeforePause, Where::InPauseAtDeadline, Where::InPauseWithTimeLeft})
    {
        std::optional<Cas::ConfirmAnswer> live_answer;
        for (const auto & arm : arms)
        {
            SCOPED_TRACE(String(arm.name) + "/" + std::to_string(static_cast<int>(where)));
            CopyConfirmPollFixture fx;
            ASSERT_TRUE(fx.source.has_value());
            std::function<void()> stop;
            if (where == Where::BeforePause)
            {
                fx.on_snapshot = [&]
                {
                    fx.moveSlot();
                    stop();
                };
                fx.pause_advance_ms = fx.window_ms;
            }
            else
            {
                fx.moveSlotOnce();
                fx.on_pause = [&]
                {
                    if (auto once = std::exchange(stop, nullptr))
                        once();
                };
                fx.pause_advance_ms = where == Where::InPauseAtDeadline ? fx.window_ms : 0;
            }

            std::optional<Cas::ConfirmAnswer> answer;
            const int code = inQueryStoppedBy(arm, [&](const std::function<void()> & stop_owner)
            {
                stop = stop_owner;
                answer = fx.access->confirmCopySource(*fx.source);
            });

            if (arm.background)
            {
                EXPECT_EQ(code, ErrorCodes::ABORTED) << "the poll answered a stopped background owner";
                EXPECT_EQ(fx.pauses.load(), where == Where::BeforePause ? 0u : 1u);
                continue;
            }
            EXPECT_EQ(code, 0);
            ASSERT_TRUE(answer.has_value());
            if (arm.live)
            {
                EXPECT_NE(*answer, Cas::ConfirmAnswer::Yes) << "positive control: the slot moved";
                live_answer = answer;
                continue;
            }
            EXPECT_EQ(answer, live_answer) << "a stopped query gets the live owner's answer";
            EXPECT_GE(fx.pauses.load(), 1u) << "the poll went on past the stop";
        }
    }
}

}

/// A stopped background owner never receives `Unknown` from the poll, wherever the stop lands.
TEST(CASPartFolderAccess, BackgroundStopDuringConfirmPauseThrowsNotUnknown)
{
    expectStopDuringConfirmPause(backgroundStopArms());
}

/// The confirm poll is no safe point for a query: a killed or timed-out query gets what a live owner gets.
TEST(CASPartFolderAccess, KilledQuerysConfirmPollGetsTheLiveAnswer)
{
    expectStopDuringConfirmPause(queryStopArms());
}

namespace
{

/// A source pinned to a table a remount replaced: its `Unknown` is one-way.
void expectOneWayUnknownForStoppedOwner(const std::vector<StopArm> & arms)
{
    for (const auto & arm : arms)
    {
        SCOPED_TRACE(arm.name);
        CopyConfirmPollFixture fx;
        ASSERT_TRUE(fx.source.has_value());
        fx.rewriteSlot([](Cas::MountLease & lease)
        {
            lease.gc_fenced = true;
            lease.seq += 1;
        });
        ASSERT_TRUE(fx.store->tryRemountOnce());
        Cas::ConfirmAnswer answer = Cas::ConfirmAnswer::Yes;

        const int code = inQueryStoppedBy(arm, [&](const std::function<void()> & stop)
        {
            stop();
            answer = fx.access->confirmCopySource(*fx.source);
        });

        EXPECT_EQ(code, arm.background ? ErrorCodes::ABORTED : 0);
        if (!arm.background)
            EXPECT_EQ(answer, Cas::ConfirmAnswer::Unknown) << "the pinned table is retired";
        EXPECT_EQ(fx.pauses.load(), 0u);
    }
}

}

/// A one-way `Unknown` is not handed to a stopped background owner.
TEST(CASPartFolderAccess, BackgroundStoppedOwnerIsNotHandedAOneWayUnknown)
{
    expectOneWayUnknownForStoppedOwner(backgroundStopArms());
}

/// A live owner and a killed or timed-out query get the one-way `Unknown`.
TEST(CASPartFolderAccess, KilledQueryIsHandedTheOneWayUnknown)
{
    expectOneWayUnknownForStoppedOwner(queryStopArms());
}

namespace
{

/// A rename whose copy confirm meets a moved slot; each arm's owner stops in the confirm pause.
void expectStoppedRenameOutcome(const std::vector<StopArm> & arms)
{
    std::optional<int> live_code;
    std::optional<bool> live_source_kept;
    for (const auto & arm : arms)
    {
        SCOPED_TRACE(arm.name);
        CopyConfirmPollFixture fx;
        ASSERT_TRUE(fx.source.has_value());
        const Cas::RootNamespace to{"srv/t2"};
        fx.access->setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, [&]
        {
            publishPart(fx.store, to, "dst", {inlineEntry("f", "live")});
        });
        SCOPE_EXIT({ fx.access->setHookForTest(Cas::CachedPartFolderAccess::TestHook::BeforeDestinationPublish, nullptr); });
        fx.moveSlotOnce();
        fx.pause_advance_ms = fx.window_ms;
        std::function<void()> stop;
        size_t journal_at_stop = 0;
        fx.on_pause = [&]
        {
            journal_at_stop = fx.backend->journal().size();
            if (auto once = std::exchange(stop, nullptr))
                once();
        };

        const int code = inQueryStoppedBy(arm, [&](const std::function<void()> & stop_owner)
        {
            stop = stop_owner;
            fx.access->republishRef({fx.ns, "src"}, {to, "dst"});
        });
        const auto journal = fx.backend->journal();
        size_t destination_reads_after_stop = 0;
        for (size_t i = journal_at_stop; i < journal.size(); ++i)
            for (const String & key : journal[i].keys)
                destination_reads_after_stop += journal[i].verb == JournalVerb::Read && key.contains("/manifests/" + to.string() + "/");
        const bool source_kept = fx.access->existsRef({fx.ns, "src"}, Cas::Freshness::ForceFresh);

        if (arm.background)
        {
            EXPECT_EQ(code, ErrorCodes::ABORTED) << "the rename was settled for a stopped background owner";
            EXPECT_EQ(destination_reads_after_stop, 0u) << "the destination was read again after the stop";
            EXPECT_TRUE(source_kept) << "the source was dropped";
            continue;
        }
        if (arm.live)
        {
            EXPECT_GT(destination_reads_after_stop, 0u) << "positive control: the live owner reads the destination again";
            EXPECT_EQ(code, 0) << "positive control: the live owner takes the equal committed destination";
            EXPECT_FALSE(source_kept) << "positive control: the live owner's rename drops the source";
            live_code = code;
            live_source_kept = source_kept;
            continue;
        }
        ASSERT_TRUE(live_code.has_value()) << "the live arm runs first";
        EXPECT_EQ(code, *live_code) << "a stopped query's rename ends as a live owner's";
        EXPECT_EQ(source_kept, *live_source_kept);
        EXPECT_GT(destination_reads_after_stop, 0u);
    }
}

}

/// A stopped background owner leaves the destination unread and the source in place: an `Unknown` answer would
/// send `republishRef` to read the destination again and take an equal committed one as the result.
TEST(CASPartFolderAccess, BackgroundStoppedRenameDoesNotReadDestinationAgainOrDropSource)
{
    expectStoppedRenameOutcome(backgroundStopArms());
}

/// A killed or timed-out query's rename reads the destination again and ends as a live owner's does.
TEST(CASPartFolderAccess, KilledQuerysRenameEndsAsALiveOwnersDoes)
{
    expectStoppedRenameOutcome(queryStopArms());
}

/// A stopped owner's first pass still sends its slot read: only a pass after the first is refused.
TEST(CASPartFolderAccess, StoppedOwnersFirstConfirmPassStillReadsTheSlot)
{
    CopyConfirmPollFixture fx;
    ASSERT_TRUE(fx.source.has_value());
    const uint64_t reads_before = fx.backend->getCount(fx.slotKey());
    Cas::ConfirmAnswer answer = Cas::ConfirmAnswer::Unknown;

    const int code = inQueryThrownCode([&](Cas::tests::CasKillableQuery & query)
    {
        query.kill();
        answer = fx.access->confirmCopySource(*fx.source);
    });

    EXPECT_EQ(code, 0);
    EXPECT_EQ(answer, Cas::ConfirmAnswer::Yes);
    EXPECT_EQ(fx.backend->getCount(fx.slotKey()) - reads_before, 1u) << "the first pass did not read the slot";
}

/// A slot read that fails with the owner's verdict is not an unreadable slot: it is not counted as a refusal.
TEST(CASPartFolderAccess, StoppedOwnersFailedSlotReadIsNotCountedAsUnreadable)
{
    CopyConfirmPollFixture fx;
    ASSERT_TRUE(fx.source.has_value());
    Cas::tests::CasKillableQuery * running = nullptr;
    fx.on_snapshot = [&]
    {
        Cas::CasRequests requests = DB::Cas::tests::openRequestsForTest(*fx.backend);
        Cas::CasOperation op = requests.admit();
        ASSERT_EQ(op.removeCurrent(fx.slotKey(), Cas::Retry::standard()), Cas::Removal::Removed);
        running->kill();
    };
    const uint64_t before = ProfileEvents::global_counters[ProfileEvents::CASRelinkConfirmRefusedSlotUnreadable];

    const int code = inQueryThrownCode([&](Cas::tests::CasKillableQuery & query)
    {
        running = &query;
        fx.access->confirmCopySource(*fx.source);
    });

    EXPECT_EQ(code, ErrorCodes::QUERY_WAS_CANCELLED);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASRelinkConfirmRefusedSlotUnreadable] - before, 0u);
}

TEST(CASObjectEvents, ManifestWrittenWithInlinePayloadBytes)
{
    auto store = openPoolForTest(std::make_shared<CountingBackend>());
    const Cas::RootNamespace ns{"srv/events"};
    auto build = store->beginPartWrite(Cas::PartWriteInfo{.intended_ref = ns.string() + "/part_1",
                                                  .intended_namespace = ns, .op = Cas::ProvenanceOp::Insert});
    const uint64_t manifests_before = ProfileEvents::global_counters[ProfileEvents::CASManifestsWritten];
    const uint64_t inline_before = ProfileEvents::global_counters[ProfileEvents::CASInlineFilesWrittenBytes];

    (void)build->stageManifest({inlineEntry("a.txt", String(10, 'a')), inlineEntry("b.txt", String(20, 'b')),
                                blobEntryFor("data.bin", u128Of("events-manifest-blob"), 1000)});

    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASManifestsWritten] - manifests_before, 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASInlineFilesWrittenBytes] - inline_before, 30u);
}

TEST(CASObjectEvents, InlineOnlyPartWritesNoBlob)
{
    auto store = openPoolForTest(std::make_shared<CountingBackend>());
    const Cas::RootNamespace ns{"srv/events"};
    const uint64_t manifests_before = ProfileEvents::global_counters[ProfileEvents::CASManifestsWritten];
    const uint64_t inline_before = ProfileEvents::global_counters[ProfileEvents::CASInlineFilesWrittenBytes];
    const uint64_t written_before = ProfileEvents::global_counters[ProfileEvents::CASBlobsWritten];
    const uint64_t reused_before = ProfileEvents::global_counters[ProfileEvents::CASBlobsReused];

    publishPart(store, ns, "part_1", {inlineEntry("checksums.txt", "inline-only")});

    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASManifestsWritten] - manifests_before, 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASInlineFilesWrittenBytes] - inline_before, String("inline-only").size());
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASBlobsWritten] - written_before, 0u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASBlobsReused] - reused_before, 0u);
}
