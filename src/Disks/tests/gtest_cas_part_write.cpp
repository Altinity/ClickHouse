#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <future>
#include <utility>
#include <mutex>
#include <span>
#include <thread>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestMetrics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobMetaFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobEnvelopeFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasPartManifestFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <Disks/tests/cas_killable_query.h>
#include <Disks/tests/cas_test_helpers.h>
#include <IO/ReadBufferFromString.h>
#include <IO/HashingReadBuffer.h>
#include <IO/ReadBufferFromMemory.h>
#include <IO/WriteBuffer.h>
#include <IO/WriteBufferFromString.h>
#include <IO/WriteHelpers.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <Poco/Exception.h>
#include <base/defines.h>
#include "config.h"
#include "cas_log_triples.h"

namespace ProfileEvents
{
extern const Event CASBlobsReused;
extern const Event CASBlobsReusedBytes;
extern const Event CASBlobsWritten;
extern const Event CASRetryLater;
}

namespace DB::ErrorCodes
{
extern const int BAD_ARGUMENTS;
extern const int FILE_DOESNT_EXIST;
extern const int INVALID_STATE;
extern const int LOGICAL_ERROR;
extern const int NOT_IMPLEMENTED;
extern const int ABORTED;
extern const int CORRUPTED_DATA;
extern const int LIMIT_EXCEEDED;
extern const int NETWORK_ERROR;
extern const int QUERY_WAS_CANCELLED;
extern const int TIMEOUT_EXCEEDED;
extern const int UNKNOWN_EXCEPTION;
extern const int READONLY;
}

using namespace DB::Cas;
using DB::Cas::tests::expectThrowsCode;
using DB::Cas::tests::expectThrowsCodeWithMessage;
using DB::Cas::tests::idOf;
using DB::Cas::tests::injectRetire;
using DB::Cas::tests::streamingHexOf;
using DB::Cas::tests::u128Of;
using DB::Cas::tests::writeRawBlobBody;

namespace
{

PoolPtr openPool(const std::shared_ptr<InMemoryBackend> & b)
{
    return Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
}

/// Run the mount plane's request engine on a virtual clock that its own reissue sleep advances -- the
/// plane every write below is admitted on. A policy that has to be EXHAUSTED then closes in
/// microseconds of wall clock instead of a real request window, and a policy that merely reissues costs
/// no sleep at all, so these tests pin retry semantics and never a schedule.
/// The clock a test installed on the mount plane, handed back so the test can assert that the pacing
/// really ran on it. It does not make a LOST injection fast -- each fault double's attempt cap does
/// that -- but it does say that the reissues this test claims to drive were the injected clock's and
/// not the wall clock's.
struct VirtualRequestClock
{
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::shared_ptr<std::atomic<uint64_t>> sleeps;
};

/// `step_ms` is a FLOOR on how far each sleep moves the clock. A test that must see a policy exhaust
/// raises it so the window closes after a countable handful of attempts rather than after however many
/// near-zero jitter draws fit into the request window.
VirtualRequestClock useVirtualMountRequestClock(const PoolPtr & store, uint64_t step_ms = 0)
{
    const VirtualRequestClock clock{std::make_shared<std::atomic<uint64_t>>(0),
                                    std::make_shared<std::atomic<uint64_t>>(0)};
    store->mountRequests().setNowFnForTest([now = clock.now] { return now->load(); });
    /// `+ 1` because a jittered draw may be zero, and a clock that can stand still never closes the
    /// window.
    store->mountRequests().setSleepFnForTest(
        [now = clock.now, sleeps = clock.sleeps, step_ms](uint64_t ms)
        {
            sleeps->fetch_add(1);
            now->fetch_add(std::max(ms, step_ms) + 1);
        });
    return clock;
}

/// Start a build whose owning manifest namespace + final ref name are `ns`/`ref` (promote/stageManifest
/// derive the manifest namespace by splitting PartWriteInfo::intended_ref on the LAST '/').
PartWriteTxnPtr startBuildFor(const PoolPtr & s, const RootNamespace & ns, const String & ref)
{
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/" + ref;
    return s->beginPartWrite(info);
}

/// A one-entry Blob ManifestEntry for `payload` at `path` (the build's stageManifest entry).
ManifestEntry blobManifestEntry(const String & path, const String & payload)
{
    ManifestEntry e;
    e.path = path;
    e.placement = EntryPlacement::Blob;
    e.ref = BlobRef{BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(payload))};

    e.blob_size = payload.size();
    return e;
}

/// The streaming (production-convention) `BlobRef` of `payload` — CityHash128 at the write width.
BlobRef streamRefOf(const String & payload)
{
    return BlobRef{BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(hexToU128(streamingHexOf(payload)))};
}

ManifestEntry blobManifestEntryStreaming(const String & path, const String & payload)
{
    ManifestEntry e;
    e.path = path;
    e.placement = EntryPlacement::Blob;
    e.ref = streamRefOf(payload);

    e.blob_size = payload.size();
    return e;
}

PartWriteTxnPtr precommittedBuildForPayload(
    const PoolPtr & store, const RootNamespace & ns, const String & ref, const String & payload)
{
    auto build = startBuildFor(store, ns, ref);
    const ManifestId manifest = build->stageManifest({blobManifestEntry("data.bin", payload)});
    build->precommitAdd(ns, ref, manifest);
    return build;
}

ManifestId durablyPrecommit(
    const PartWriteTxnPtr & build,
    const RootNamespace & ns,
    const String & ref,
    std::vector<ManifestEntry> entries)
{
    const ManifestId manifest = build->stageManifest(std::move(entries));
    build->precommitAdd(ns, ref, manifest);
    return manifest;
}

/// The full single-blob write flow (EDGE-BEFORE-OBSERVE wiring order):
/// stageManifest(one entry) -> precommitAdd -> putBlob -> promote. Returns the committed ManifestId.
ManifestId publishOneBlobPart(
    const PoolPtr & s, const RootNamespace & ns, const String & ref, const String & path, const String & payload)
{
    auto build = startBuildFor(s, ns, ref);
    const ManifestId id = build->stageManifest({blobManifestEntry(path, payload)});
    build->precommitAdd(ns, ref, id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(ns, ref, build->buildId(), id);
    return id;
}

/// A one-shot backend hook (mirrors the WriteCountingBackend delegation pattern in gtest_cas_pool.cpp):
/// it delegates every op to a wrapped Backend, but the FIRST time the target key is HEADed it fires an
/// exact-incarnation delete of that key AFTER computing the (present) HEAD result and BEFORE returning
/// it — GC emptying the key underneath the writer's observation, so the writer decides from a HEAD
/// whose object no longer exists. `fired` is public because a test that does not assert it cannot tell
/// a plumbed fault from an unplumbed one.
class HeadThenDeleteOnceBackend final : public DB::Cas::Backend
{
public:
    HeadThenDeleteOnceBackend(BackendPtr inner_, String target_key_, Etag condemned_)
        : inner(std::move(inner_)), target_key(std::move(target_key_)),
          condemned_value(PersistedEtag::capture(condemned_).value) {}

    bool supportsListTokens() const override { return inner->supportsListTokens(); }

    /// The fault sits on the HEAD primitive, which is the only path a writer's mandatory HEAD takes.
    std::optional<Raw> read(const String & key, TransportAccess & access) override { return inner->read(key, access); }
    std::optional<RawMeta> head(const String & key, TransportAccess & access) override
    {
        const auto observed = inner->head(key, access);
        if (key == target_key && !fired)
        {
            fired = true;
            /// Fires here: after the inner HEAD observation, before it is returned to the writer.
            inner->remove(target_key, condemned_value, access);
        }
        return observed;
    }
    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override { return inner->list(prefix, cursor, limit, access); }
    RawRemoval remove(const String & key, const String & expected_value, TransportAccess & access) override { return inner->remove(key, expected_value, access); }
    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override { inner->removeManyWriteOnce(keys, access); }
    size_t bulkDeleteKeyLimit() const override { return inner->bulkDeleteKeyLimit(); }
    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value, TransportAccess & access) override
    {
        return inner->write(key, bytes, expected_value, access);
    }
    std::unique_ptr<DB::ReadBuffer> stream(const String & key, TransportAccess & access) override { return inner->stream(key, access); }
    void publish(const BlobPublishRequest & request, TransportAccess & access) override { inner->publish(request, access); }
    Dialect dialect() const override { return inner->dialect(); }

    bool fired = false;

private:
    BackendPtr inner;
    String target_key;
    String condemned_value;
};

/// Forces two writers to complete their absent `HEAD` observations before either can publish.
class RacingBlobPublicationBackend final : public InMemoryBackend
{
public:
    /// Unhide the legacy overload the primitive override below would otherwise hide.
    using InMemoryBackend::head;
    void watch(String key_)
    {
        std::lock_guard lock(mutex);
        key = std::move(key_);
        head_calls = 0;
        publish_calls = 0;
    }

    /// Both faults sit on the transport primitives: a writer's mandatory HEAD and its publication both
    /// reach the store through them.
    std::optional<RawMeta> head(const String & requested_key, TransportAccess & access) override
    {
        if (requested_key != key)
            return InMemoryBackend::head(requested_key, access);

        const std::optional<RawMeta> observed = InMemoryBackend::head(requested_key, access);
        std::unique_lock lock(mutex);
        ++head_calls;
        cv.notify_all();
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return head_calls >= 2; });
        return observed;
    }

    void publish(const BlobPublishRequest & request, TransportAccess & access) override
    {
        if (request.destination_key == key)
        {
            std::lock_guard lock(mutex);
            ++publish_calls;
        }
        InMemoryBackend::publish(request, access);
    }

    String key;
    std::mutex mutex;
    std::condition_variable cv;
    size_t head_calls = 0;
    size_t publish_calls = 0;
};

}

TEST(CASPartWrite, RacingWritersBothHeadMissAndPublishEquivalentBodies)
{
    auto backend = std::make_shared<RacingBlobPublicationBackend>();
    auto store = openPool(backend);
    const String payload = "two-racing-mandatory-head-writers";
    const BlobRef ref = idOf(payload);
    auto first = precommittedBuildForPayload(store, RootNamespace{"srv1/racing-a"}, "part", payload);
    auto second = precommittedBuildForPayload(store, RootNamespace{"srv1/racing-b"}, "part", payload);
    backend->watch(store->layout().blobKey(ref));

    std::exception_ptr first_error;
    std::exception_ptr second_error;
    std::thread first_thread([&]
    {
        try
        {
            first->putBlob(ref, BlobSource::fromString(payload));
        }
        catch (...)
        {
            first_error = std::current_exception();
        }
    });
    std::thread second_thread([&]
    {
        try
        {
            second->putBlob(ref, BlobSource::fromString(payload));
        }
        catch (...)
        {
            second_error = std::current_exception();
        }
    });
    first_thread.join();
    second_thread.join();

    EXPECT_EQ(first_error, nullptr);
    EXPECT_EQ(second_error, nullptr);
    EXPECT_EQ(backend->head_calls, 2u);
    EXPECT_EQ(backend->publish_calls, 2u)
        << "both equivalent writers may publish after racing absent observations";
    EXPECT_EQ(first->dependencyProof(ref), BlobDependencyProof::Materialized);
    EXPECT_EQ(second->dependencyProof(ref), BlobDependencyProof::Materialized);
    OperationForTest op(*backend);
    const auto stored = (*op).read(store->layout().blobKey(ref), Retry::once());
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->bytes.substr(store->poolMeta().blob_header_len), payload);
}

TEST(CASPartWrite, WrongSizeSourcePublishesNothing)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPool(backend);
    const String expected_payload = "declared-eleven-bytes";
    const BlobRef ref = idOf(expected_payload);
    auto build = precommittedBuildForPayload(
        store, RootNamespace{"srv1/wrong-size-publication"}, "part", expected_payload);

    BlobSource source;
    source.size = 11;
    source.open = []() -> std::unique_ptr<DB::ReadBuffer>
    {
        return std::make_unique<DB::ReadBufferFromOwnString>(String("short"));
    };

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        build->putBlob(ref, std::move(source));
    });
    OperationForTest op(*backend);
    EXPECT_FALSE((*op).head(store->layout().blobKey(ref), Retry::once()).has_value());
}

TEST(CASRequests, EveryRetryLaterHelperCountsOnce)
{
    const auto count = [] { return ProfileEvents::global_counters[ProfileEvents::CASRetryLater]; };

    auto before = count();
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [] { throwCasWriteRetryLater("write reason"); });
    EXPECT_EQ(count() - before, 1);

    before = count();
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [] { throwCasRequestRetryLater("request reason"); });
    EXPECT_EQ(count() - before, 1);

    before = count();
    const auto exception = makeCasWriteRetryLaterException("exception reason");
    EXPECT_EQ(exception.code(), DB::ErrorCodes::NETWORK_ERROR);
    EXPECT_EQ(count() - before, 1);

    before = count();
    const auto shared = makeCasWriteRetryLaterExceptionPtr("shared reason");
    EXPECT_EQ(count() - before, 1);

    before = count();
    const auto waiter_a = shared;
    const auto waiter_b = shared;
    const auto waiter_c = shared;
    EXPECT_EQ(count() - before, 0);
    EXPECT_TRUE(waiter_a && waiter_b && waiter_c);
}

TEST(CASPartWriteTxn, ACancelledBuildCountsItsRetryLater)
{
    auto s = openPool(std::make_shared<InMemoryBackend>());
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");
    build->cancelForNamespaceRemoval(ns);

    const auto before = ProfileEvents::global_counters[ProfileEvents::CASRetryLater];
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "PartWriteTxn cancelled", [&] { build->stageManifest({}); });
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASRetryLater] - before, 1);
}

TEST(CASPartWriteTxn, PutBlobWritesEnvelopeWithFixedHeader)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/envelope"};
    auto build = precommittedBuildForPayload(s, ns, "part", "hello world");
    auto ref = build->putBlob(idOf("hello world"), BlobSource::fromString("hello world"));
    EXPECT_EQ(ref.size, 11u);

    OperationForTest op(*b);
    auto raw = (*op).read(s->layout().blobKey(ref.ref), Retry::once());
    ASSERT_TRUE(raw.has_value());
    auto h = decodeEnvelopeHeader(raw->bytes, raw->bytes.size(), ObjectKind::Blob);
    EXPECT_EQ(h.header_len, s->poolMeta().blob_header_len);   /// 256
    /// `logical_size`/`logical_hash` were dropped 2026-07-11, and `domain_id` in codecs-v3 phase 7
    /// (the pool id no longer travels in the envelope) — identity is the content key and the payload
    /// starts at the fixed offset `header_len`.
    EXPECT_EQ(h.build_id, build->buildId());
    EXPECT_NE(h.incarnation_tag, UInt128{});
    EXPECT_EQ(raw->bytes.substr(h.header_len), "hello world");
}

TEST(CASPartWriteTxn, StageManifestUsesPerBuildOrdinals)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"test/tbl@cas@"};

    auto build = startBuildFor(s, ns, "all_1_1_0");
    const ManifestId first = build->stageManifest({blobManifestEntry("a.bin", "a")});
    const ManifestId second = build->stageManifest({blobManifestEntry("b.bin", "b")});

    EXPECT_EQ(first.ref.writer_epoch, s->writerEpoch());
    EXPECT_EQ(first.ref.build_sequence, build->buildSeq());
    EXPECT_EQ(first.ref.manifest_ordinal, 1u);
    EXPECT_EQ(second.ref.writer_epoch, first.ref.writer_epoch);
    EXPECT_EQ(second.ref.build_sequence, first.ref.build_sequence);
    EXPECT_EQ(second.ref.manifest_ordinal, 2u);
    /// Canonical hex build directory (spec §Manifest Identifier): `<epoch-hex>-<build-seq-hex>/`.
    const String build_segment = renderRefTxnId(RefTxnId{s->writerEpoch(), build->buildSeq()});
    EXPECT_EQ(s->layout().manifestKey(first), "p/cas/manifests/test/tbl@cas@/" + build_segment + "/000001.zst");
    EXPECT_EQ(s->layout().manifestKey(second), "p/cas/manifests/test/tbl@cas@/" + build_segment + "/000002.zst");

    auto next_build = startBuildFor(s, ns, "all_2_2_0");
    const ManifestId next = next_build->stageManifest({blobManifestEntry("c.bin", "c")});
    EXPECT_EQ(next.ref.writer_epoch, first.ref.writer_epoch);
    EXPECT_NE(next.ref.build_sequence, first.ref.build_sequence);
    EXPECT_EQ(next.ref.manifest_ordinal, 1u);
}

/// The last ordinal of a build stages and promotes. The next one is refused before a body write, and a new
/// build starts at 1.
TEST(CASPartWriteTxn, StageManifestOrdinalCap)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPool(backend);
    const RootNamespace ns{"srv1/manifest-ordinal-cap"};
    const auto manifest_keys = [&]
    {
        OperationForTest op(*backend);
        return (*op).list(store->layout().manifestNamespacePrefix(ns), "", 10, Retry::once()).keys.size();
    };

    auto build = startBuildFor(store, ns, "part");
    build->setNextManifestOrdinalForTest(kMaxManifestOrdinal);
    const ManifestId last = build->stageManifest({});
    EXPECT_EQ(last.ref.manifest_ordinal, kMaxManifestOrdinal);
    ASSERT_EQ(manifest_keys(), 1u);

    expectThrowsCodeWithMessage(DB::ErrorCodes::LIMIT_EXCEEDED, "manifest ordinal cap", [&] { build->stageManifest({}); });
    EXPECT_EQ(manifest_keys(), 1u);

    build->precommitAdd(ns, "part", last);
    build->promote(ns, "part", build->buildId(), last);
    const auto resolved = store->resolveRef(ns, "part");
    ASSERT_TRUE(resolved);
    EXPECT_EQ(resolved->manifest_id, last);

    auto next_build = startBuildFor(store, ns, "next_part");
    EXPECT_EQ(next_build->stageManifest({}).ref.manifest_ordinal, 1u);
}

/// B171: the `cas_owner` owner-triple stamping (`PartWriteTxn::ownerMeta`) was DELETED — protection is now
/// the build-root precommit edge (reachability), not revocable object metadata GC reads per-candidate.
/// The old `CASPartWriteTxn.BlobCarriesOwnerTripleInMetadata` asserted that stamping; its coverage is replaced
/// by the build-root precommit/reclaim tests (`CASPartWriteTxnRoot*`, `CASPartWriteTxnRootDangle*`), which prove a
/// written-but-unreferenced object is protected by a live precommit and collectable once it is abandoned.

TEST(CASPartWriteTxn, PutBlobDedupSecondWriterAdopts)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);

    /// First writer publishes under its durable precommit edge.
    auto build_a = precommittedBuildForPayload(s, RootNamespace{"srv/tbl-a"}, "ref_a", "dup");
    auto ref_a = build_a->putBlob(idOf("dup"), BlobSource::fromString("dup"));
    OperationForTest op(*b);
    const auto head_a = (*op).head(s->layout().blobKey(ref_a.ref), Retry::once());
    ASSERT_TRUE(head_a.has_value());
    const Etag token_a = head_a->etag;

    /// Second writer ADOPTS — the adopt must happen under a durable precommit edge (EDGE-BEFORE-OBSERVE:
    /// stageManifest -> precommitAdd -> putBlob), so give build_b the wiring order.
    const RootNamespace ns_b{"srv/tbl"};
    auto build_b = startBuildFor(s, ns_b, "ref_b");
    const ManifestId id_b = build_b->stageManifest({blobManifestEntry("data.bin", "dup")});
    build_b->precommitAdd(ns_b, "ref_b", id_b);
    auto ref_b = build_b->putBlob(idOf("dup"), BlobSource::fromString("dup"));

    EXPECT_EQ(ref_b.ref, ref_a.ref);
    /// A's incarnation survives — the second writer adopts, nothing was overwritten.
    const auto head_a_after = (*op).head(s->layout().blobKey(ref_a.ref), Retry::once());
    ASSERT_TRUE(head_a_after.has_value());
    EXPECT_EQ(tokenText(head_a_after->etag), tokenText(token_a));
}

/// A pre-existing body whose incarnation has no intent is adopted: no re-upload, and the pre-seeded
/// incarnation's token survives untouched.
TEST(CASPartWriteTxn, PutBlobAdoptsWhenNoIntentExists)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);

    const String payload = "adopt-meta-payload";
    const UInt128 hash = u128Of(payload);
    const BlobRef id = idOf(payload);
    const String blob_key = s->layout().blobKey(id);

    /// Pre-seed a body big enough that `ensureBlobPresent`'s logical-size guard (hr.size - header_len)
    /// does not underflow, plus an INDEPENDENT Clean meta — deliberately NOT via a real putBlob (so the
    /// adopt decision below cannot be riding on THIS task's own fresh-upload meta write).
    const uint64_t header_len = s->poolMeta().blob_header_len;
    String raw_body(header_len, '\0');
    raw_body += payload;
    writeRawBlobBody(*b, s->layout(), hash, raw_body);
    OperationForTest op(*b);
    const auto head0 = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(head0.has_value());
    const Etag t0 = head0->etag;

    /// Adopt must happen under a durable precommit edge (EDGE-BEFORE-OBSERVE), mirroring
    /// PutBlobDedupSecondWriterAdopts above.
    const RootNamespace ns{"srv/tbl"};
    auto build = startBuildFor(s, ns, "ref_adopt");
    const ManifestId manifest_id = build->stageManifest({blobManifestEntry("data.bin", payload)});
    build->precommitAdd(ns, "ref_adopt", manifest_id);
    auto ref = build->putBlob(id, BlobSource::fromString(payload));

    EXPECT_EQ(ref.ref, id);
    /// Adopted: the pre-seeded incarnation survives untouched — no putOverwrite/re-upload happened.
    const auto head1 = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(head1.has_value());
    EXPECT_EQ(tokenText(head1->etag), tokenText(t0));

}

/// A putBlob call without the mandatory durable precommit must fail closed before either observing or
/// publishing a body. This is the intentional negative fixture for the writer-readiness contract.
TEST(CASPartWriteTxnDeathTest, AdoptBeforePrecommitFailsClosed)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);

    const String payload = "adopt-before-precommit-payload";
    const UInt128 hash = u128Of(payload);
    const BlobRef id = idOf(payload);

    /// Pre-seed a present body with no intent (padded past the pool header so the logical-size guard does not
    /// underflow), so a putBlob that got past the precommit check would take the adoption branch.
    const uint64_t header_len = s->poolMeta().blob_header_len;
    String raw_body(header_len, '\0');
    raw_body += payload;
    writeRawBlobBody(*b, s->layout(), hash, raw_body);

    /// Start a build but DO NOT call precommitAdd.
    const RootNamespace ns{"srv/tbl"};
    auto build = startBuildFor(s, ns, "ref_adopt");

    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->putBlob(id, BlobSource::fromString(payload));
        },
        "durable precommit required");
}

/// An intent at the observed incarnation makes putBlob displace the body: a fresh token, and the old one never
/// returns.
TEST(CASPartWriteTxn, PutBlobRepublishesWhenTheIntentIsPresent)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);

    const String payload = "republish-meta-payload";
    const UInt128 hash = u128Of(payload);
    const BlobRef id = idOf(payload);
    const String blob_key = s->layout().blobKey(id);

    const uint64_t header_len = s->poolMeta().blob_header_len;
    String raw_body(header_len, '\0');
    raw_body += payload;
    writeRawBlobBody(*b, s->layout(), hash, raw_body);
    DB::Cas::tests::plantIntentForCurrentBody(*b, s->layout(), DB::Cas::tests::legacyMetaTestRef(hash));
    OperationForTest op(*b);
    const auto head0 = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(head0.has_value());
    const Etag t0 = head0->etag;

    auto build = precommittedBuildForPayload(
        s, RootNamespace{"srv1/republish-meta"}, "part", payload);
    auto ref = build->putBlob(id, BlobSource::fromString(payload));
    EXPECT_EQ(ref.ref, id);

    /// Resurrected: the condemned incarnation was displaced by a fresh one.
    const auto hr = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(hr.has_value());
    EXPECT_NE(tokenText(hr->etag), tokenText(t0)) << "a condemned incarnation must be displaced by a fresh publication";
    EXPECT_EQ((*op).remove(blob_key, t0, Retry::once()), Removal::Mismatch)
        << "the condemned token must never return (INV-NO-RETURN)";

    EXPECT_FALSE(DB::Cas::tests::objectPresent(*b, *DB::Cas::tests::intentKeyOfCurrentBody(*b, s->layout(), id)))
        << "the fresh incarnation has no intent";
}

TEST(CASPartWriteTxn, PutBlobWrongSizeFailsClosed)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    auto build = precommittedBuildForPayload(
        s, RootNamespace{"srv1/wrong-size"}, "part", "hello world");

    BlobSource lying;
    lying.size = 11;   /// declares 11 but writes 5
    lying.open = []() -> std::unique_ptr<DB::ReadBuffer>
    { return std::make_unique<DB::ReadBufferFromOwnString>(String("short")); };

    const BlobRef id = idOf("hello world");
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        build->putBlob(id, std::move(lying));
    });
    /// The cancelled stream created nothing.
    OperationForTest op(*b);
    EXPECT_FALSE((*op).head(s->layout().blobKey(id), Retry::once()).has_value());
}

/// A writer refuses an existing body shorter than its envelope and does not publish over it. It cannot tell
/// who wrote that body, and an overwrite would destroy the evidence.
TEST(CASPartWriteTxn, PutBlobRefusesAnExistingBodyShorterThanItsEnvelope)
{
    const String payload = "payload over a truncated body";
    const BlobRef id = idOf(payload);
    for (const bool empty : {true, false})
    {
        SCOPED_TRACE(empty ? "empty body" : "body one byte below the envelope length");
        auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
        auto store = openPool(backend);
        const String blob_key = store->layout().blobKey(id);
        const String truncated(empty ? 0 : store->poolMeta().blob_header_len - 1, 'x');
        writeRawBlobBody(*backend, store->layout(), u128Of(payload), truncated);
        OperationForTest op(*backend);
        const auto before = (*op).read(blob_key, Retry::once());
        ASSERT_TRUE(before);
        ASSERT_EQ(before->bytes, truncated);

        auto build = precommittedBuildForPayload(store, RootNamespace{"srv1/truncated-body"}, "part", payload);
        expectThrowsCodeWithMessage(DB::ErrorCodes::CORRUPTED_DATA, "is below envelope length", [&]
        {
            build->putBlob(id, BlobSource::fromString(payload));
        });

        EXPECT_EQ(backend->publishCount(blob_key), 0u);
        EXPECT_EQ(build->dependencyProof(id), std::nullopt);
        const auto after = (*op).read(blob_key, Retry::once());
        ASSERT_TRUE(after);
        EXPECT_EQ(after->bytes, truncated);
        EXPECT_EQ(tokenText(after->etag), tokenText(before->etag));
    }
}

/// The happy-path upload STREAMS the source directly into the put sink — it does NOT pre-materialize the
/// whole blob into an in-memory String before the I/O. We assert this by counting `open`
/// invocations: a single fresh upload must invoke it EXACTLY ONCE (streamed straight into the sink). The
/// previous implementation buffered the whole blob into a `String source_bytes` first (a full in-memory
/// copy whose peak grew ~linearly with the blob size — the OOM); that pass would invoke `open`
/// before the sink write. One invocation here is the streaming-not-materializing guarantee.
TEST(CASPartWriteTxn, PutBlobStreamsSourceOnceNoFullMaterialization)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);

    const String payload = "streamed-not-materialized";
    auto build = precommittedBuildForPayload(s, RootNamespace{"srv1/streaming"}, "part", payload);
    int invocations = 0;
    BlobSource source;
    source.size = payload.size();
    source.open = [&invocations, &payload]() -> std::unique_ptr<DB::ReadBuffer>
    {
        ++invocations;
        return std::make_unique<DB::ReadBufferFromOwnString>(payload);
    };

    auto ref = build->putBlob(idOf(payload), std::move(source));
    EXPECT_EQ(ref.size, payload.size());
    EXPECT_EQ(invocations, 1) << "happy-path upload must stream the source exactly once (no pre-materialization pass)";

    /// And the object really landed with the streamed payload (at the fixed header offset).
    OperationForTest op(*b);
    auto raw = (*op).read(s->layout().blobKey(ref.ref), Retry::once());
    ASSERT_TRUE(raw.has_value());
    auto h = decodeEnvelopeHeader(raw->bytes, raw->bytes.size(), ObjectKind::Blob);
    EXPECT_EQ(raw->bytes.substr(h.header_len), payload);
}

/// B190: reuseBlob is removed (it had no production callers post-B188). Its behaviors are now covered by:
///   - trusted adopted leaf at gate: PromoteTrustsAdoptedLeafNoProbeManifestTrust (CasPartWriteTxn) — §4
///     manifest-trust: a committed-source adopted leaf publishes with NO per-file probe; a materialized leaf
///     is edge-protected (Phase A) and never re-observed at the gate.
///   - absent adopted leaf trusted:  PromoteTrustsAdoptedLeafEvenIfBackendRaced (CasPartWriteTxn) — the D4
///     trade-off (a genuinely-absent adopted blob is caught by fsck, not the promote gate).
///   - explicit evidence: DependencyProofDistinguishesMaterializedAndTrustedManifest.
///   - no-dependency staging bug: MissingDependencyProofFailsClosed.

TEST(CASPartWriteTxnReuseBlob, DependencyProofDistinguishesMaterializedAndTrustedManifest)
{
    /// A successful publication records physical evidence without retaining the backend token in
    /// writer readiness state.
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);

    auto build = precommittedBuildForPayload(
        s, RootNamespace{"srv1/dependency-proof/materialized"}, "written", "written");

    /// A fresh upload is materialized.
    build->putBlob(idOf("written"), BlobSource::fromString("written"));
    EXPECT_EQ(build->dependencyProof(idOf("written")), BlobDependencyProof::Materialized);

    /// Observing that same live blob under a durable precommit is also materialized.
    const RootNamespace ns{"srv1/dependency-proof"};
    auto observer = startBuildFor(s, ns, "observed");
    const ManifestEntry observed_entry = blobManifestEntry("data.bin", "written");
    const ManifestId observed_manifest = observer->stageManifest({observed_entry});
    observer->precommitAdd(ns, "observed", observed_manifest);
    observer->putBlob(idOf("written"), BlobSource::fromString("written"));
    EXPECT_EQ(observer->dependencyProof(idOf("written")), BlobDependencyProof::Materialized);

    /// A committed-source manifest supplies trusted-manifest evidence without physical I/O.
    build->adoptEvidence(blobManifestEntry("f", "adopted"));
    EXPECT_EQ(build->dependencyProof(idOf("adopted")), BlobDependencyProof::TrustedManifest);

    /// An unknown hash has no proof; absence is distinct from both accepted states.
    EXPECT_EQ(build->dependencyProof(idOf("unknown")), std::nullopt);
}

/// B190: ReuseBlobCondemnedThrowsAbortedRetryable is removed (reuseBlob is gone). §4 manifest-trust: a
/// committed-source adopted leaf is TRUSTED at the promote gate (no HEAD/loadMeta probe), so a condemned
/// pool blob no longer surfaces at promote — covered by PromoteTrustsAdoptedLeafNoProbeManifestTrust.

TEST(CASPartWriteTxn, PutBlobRepublishesVanishedBodyFromHeldSource)
{
    auto b = std::make_shared<InMemoryBackend>();

    /// 1. Write payload-X via a throwaway build to create the blob; capture its token t0.
    BlobRef id;
    std::optional<Etag> t0;
    {
        auto s0 = openPool(b);
        auto build0 = precommittedBuildForPayload(
            s0, RootNamespace{"srv1/republish-vanished-seed"}, "part", "payload-X");
        id = build0->putBlob(idOf("payload-X"), BlobSource::fromString("payload-X")).ref;
        OperationForTest op(*b);
        const auto head = (*op).head(s0->layout().blobKey(id), Retry::once());
        ASSERT_TRUE(head.has_value());
        t0 = head->etag;
        build0->abandon();
    }

    /// 2. Condemn (Blob, hash(X), t0) in the retire view.
    DB::Cas::Layout layout("p");
    const String blob_key = layout.blobKey(id);
    /// v3: the writer's condemned decision is a per-hash meta point-read (not the retire-view). Condemn the
    /// meta; t0 stays as the body token the delete-hook below fires with.
    DB::Cas::tests::plantIntentForCurrentBody(*b, layout, DB::Cas::tests::legacyMetaTestRef(u128Of("payload-X")));

    /// 3. Wrap the backend so the NEXT head(blob_key) returns the (present) result and THEN deletes that
    ///    exact incarnation once — GC emptying the key underneath the writer's observation. Open a FRESH
    ///    Pool over the hook so its retire view (refreshed at open) sees the condemnation.
    auto hook = std::make_shared<HeadThenDeleteOnceBackend>(b, blob_key, *t0);
    auto s = Pool::open(hook, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    auto build = precommittedBuildForPayload(
        s, RootNamespace{"srv1/republish-vanished"}, "part", "payload-X");

    /// 4. putBlob with a re-invokable body.
    /// The mandatory `HEAD` observes the condemned body and the hook deletes it before returning.
    /// Publication then recreates the body under a fresh token without reading the condemned object.
    auto ref = build->putBlob(idOf("payload-X"), BlobSource::fromString("payload-X"));
    EXPECT_EQ(ref.ref, id);

    /// The republication below reads the same whether or not the key was emptied mid-observation, so
    /// this is what says the injected delete actually ran: a fault plumbed onto a method the writer no
    /// longer calls leaves it false. It proves the seam fires, not that the end state depended on it.
    EXPECT_TRUE(hook->fired) << "the injected delete must have run inside the mandatory HEAD";

    /// 5. The blob is present again under a FRESH token, with the same payload; and the condemned token
    ///    never returns (INV-NO-RETURN).
    OperationForTest op(*b);
    const auto hr = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(hr.has_value());
    EXPECT_NE(tokenText(hr->etag), tokenText(*t0));

    auto raw = (*op).read(blob_key, Retry::once());
    ASSERT_TRUE(raw.has_value());
    auto h = decodeEnvelopeHeader(raw->bytes, raw->bytes.size(), ObjectKind::Blob);
    EXPECT_EQ(h.header_len, s->poolMeta().blob_header_len);
    EXPECT_EQ(raw->bytes.substr(h.header_len), "payload-X");

    EXPECT_EQ((*op).remove(blob_key, *t0, Retry::once()), Removal::Mismatch);

    EXPECT_FALSE(DB::Cas::tests::objectPresent(*b, *DB::Cas::tests::intentKeyOfCurrentBody(*b, s->layout(), id)))
        << "the fresh incarnation has no intent";
}

namespace
{

/// Every `.meta` write is ambiguous, forever: the store's answer is lost on each attempt, so the
/// engine settles each one by a read and reissues, and only the policy's own window ends the call.
class AmbiguousMetaWriteBackend final : public InMemoryBackend
{
public:
    /// Past this many faulted attempts the double stops faulting and raises a deterministic local
    /// failure instead, which every loop here surfaces unchanged. A caller whose retries are no longer
    /// bounded therefore FAILS on the wrong error code rather than running until the suite times out.
    int attempt_cap = 100;
    int attempts = 0;

    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value,
                                             TransportAccess & access) override
    {
        if (!key.ends_with(".meta"))
            return InMemoryBackend::write(key, bytes, expected_value, access);
        if (++attempts > attempt_cap)
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS,
                "AmbiguousMetaWriteBackend: {} attempts exceeded the cap of {}; the caller's retries "
                "are no longer bounded", attempts, attempt_cap);
        throw Poco::TimeoutException("AmbiguousMetaWriteBackend: blob meta write response lost");
    }
};

}

/// A give-up reports the attempts it actually SENT, not merely whether it sent any. An operator
/// counting a write's retries has to count one that gave up as well as one that committed, and
/// `sent_any` cannot say how many.
TEST(CASPartWriteTxn, AGiveUpReportsHowManyAttemptsItSent)
{
    auto b = std::make_shared<AmbiguousMetaWriteBackend>();
    auto s = openPool(b);
    const VirtualRequestClock clock = useVirtualMountRequestClock(s, /*step_ms=*/10'000);
    b->attempts = 0;

    const BlobRef ref = idOf("give-up-attempt-count");
    CasOperation op = s->mountRequests().admit();
    const WriteResult result = op.create(s->layout().blobMetaKey(ref), encodeBlobMetaForTest(BlobMeta{.state = MetaState::Clean, .size = 7}), Retry::standard());

    const auto * gave_up = std::get_if<GaveUp>(&result);
    ASSERT_NE(gave_up, nullptr) << "every attempt was ambiguous and none landed";
    EXPECT_TRUE(gave_up->sent_any);
    EXPECT_GT(gave_up->attempts_sent, 1u) << "the write reissued before it gave up";
    EXPECT_EQ(gave_up->attempts_sent, static_cast<uint32_t>(b->attempts))
        << "every attempt the store saw must be in the count the give-up reports";
    EXPECT_GT(clock.sleeps->load(), 0u)
        << "the reissues were paced on the injected clock, so this exhaustion cost no wall time";
}

/// The pool's configured request window, not a literal, is what a give-up measures: with a window of
/// 15 s (just above the two envelopes a write reserves) and a clock that jumps 16 s per pause, the first
/// deadline check after one pause ends the call. The 120 s lease keeps the lease out of the verdict.
TEST(CASPartWriteTxn, AGiveUpHonoursTheConfiguredRequestWindow)
{
    constexpr uint64_t window_ms = 15'000;
    constexpr uint64_t step_ms = 16'000;
    auto b = std::make_shared<AmbiguousMetaWriteBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.mount_lease_ttl_ms = std::chrono::milliseconds(120'000);
    config.cas_request_budget.request_window_ms = window_ms;
    auto s = Pool::open(b, std::move(config));
    const VirtualRequestClock clock = useVirtualMountRequestClock(s, step_ms);
    b->attempts = 0;

    const BlobRef ref = idOf("give-up-configured-window");
    CasOperation op = s->mountRequests().admit();
    const WriteResult result = op.create(s->layout().blobMetaKey(ref), encodeBlobMetaForTest(BlobMeta{.state = MetaState::Clean, .size = 7}), Retry::standard());

    const auto * gave_up = std::get_if<GaveUp>(&result);
    ASSERT_NE(gave_up, nullptr) << "every attempt was ambiguous and none landed";
    EXPECT_EQ(gave_up->why, GaveUp::Why::Deadline);
    EXPECT_EQ(gave_up->deadline_source, GaveUp::Source::Policy);
    EXPECT_LT(clock.now->load(), 2 * (step_ms + 1)) << "the 15 s window closed at the first deadline check past it";
    EXPECT_LE(gave_up->attempts_sent, 3u);
}

/// INV-1 (revival-from-source): a condemned blob is NEVER read via GET to revive it.
/// putBlob on a condemned-dedup hit must re-upload from its OWN source bytes — never reading the
/// blob key's body. This test counts backend GETs on the blob key and asserts zero.
TEST(CASPartWriteTxn, PutBlobCondemnedDedupNeverGetsTheDyingObject)
{
    auto b = std::make_shared<DB::Cas::tests::CountingBackend>();

    /// 1. Upload blob Y via a throwaway build; capture the incarnation t0 the way GC persists it, and
    ///    let GC's exact-incarnation delete land before the writer's dedup hit.
    BlobRef id;
    PersistedEtag t0;
    {
        auto s0 = openPool(b);
        auto build0 = precommittedBuildForPayload(
            s0, RootNamespace{"srv1/condemned-absent-seed"}, "part", "payload-Y");
        id = build0->putBlob(idOf("payload-Y"), BlobSource::fromString("payload-Y")).ref;
        CasOperation op0 = s0->mountRequests().admit();
        const String seed_key = s0->layout().blobKey(id);
        const auto seeded = op0.head(seed_key, Retry::standard());
        ASSERT_TRUE(seeded.has_value());
        t0 = PersistedEtag::capture(seeded->etag);
        ASSERT_EQ(op0.remove(seed_key, seeded->etag, Retry::standard()), Removal::Removed);
        build0->abandon();
    }

    /// 2. Condemn (Blob, hash(Y), t0) in the retire view; the object is already absent.
    DB::Cas::Layout layout("p");
    const String blob_key = layout.blobKey(id);
    injectRetire(*b, layout, /*round*/ 1, /*shard*/ 0,
        {RetiredEntry{.kind = ObjectKind::Blob, .ref = DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of("payload-Y"))}, .token = t0, .size = 9}});
    {
        OperationForTest raw_op(*b);
        ASSERT_FALSE((*raw_op).head(blob_key, Retry::once()).has_value());
    }

    /// 3. Open a fresh Pool, counting GETs of the blob key from here; the retire view sees the condemnation at open.
    const uint64_t blob_gets_before = b->getCount(blob_key);
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    auto build = precommittedBuildForPayload(
        s, RootNamespace{"srv1/condemned-absent"}, "part", "payload-Y");

    /// 4. The object is absent, so `putBlob` observes absence and publishes from the held source.
    /// Even if a racing re-creation happens between observation and publication, the condemned branch
    /// must never call `Backend::get` on the blob key.
    auto ref = build->putBlob(idOf("payload-Y"), BlobSource::fromString("payload-Y"));
    EXPECT_EQ(ref.ref, id);
    EXPECT_EQ(b->getCount(blob_key) - blob_gets_before, 0u) << "INV-1: putBlob must not GET the dying object to revive it";

    /// The republished body must NOT read back as the incarnation GC condemned -- that compare is the
    /// one GC's redelete makes, so it is the one this asserts.
    CasRequests probe(b, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation probe_op = probe.admit();
    const auto after = probe_op.head(blob_key, Retry::standard());
    ASSERT_TRUE(after.has_value());
    EXPECT_FALSE(t0.matches(after->etag)) << "a fresh publication must have a fresh incarnation";
    const auto raw = probe_op.read(blob_key, Retry::standard());
    ASSERT_TRUE(raw.has_value());
    const auto hdr = decodeEnvelopeHeader(raw->bytes, raw->bytes.size(), ObjectKind::Blob);
    EXPECT_EQ(raw->bytes.substr(hdr.header_len), "payload-Y");
}

/// INV-1 variant: blob is PRESENT and condemned (GC hasn't fired the delete yet). putBlob dedup-hits
/// it via PreconditionFailed, sees condemned token, and must re-upload from source — NEVER GET.
TEST(CASPartWriteTxn, PutBlobCondemnedDedupPresentNeverGetsTheDyingObject)
{
    auto b = std::make_shared<DB::Cas::tests::CountingBackend>();

    /// 1. Upload blob Z via a throwaway build; capture the token t0.
    BlobRef id;
    std::optional<Etag> t0;
    {
        auto s0 = openPool(b);
        auto build0 = precommittedBuildForPayload(
            s0, RootNamespace{"srv1/condemned-present-seed"}, "part", "payload-Z");
        id = build0->putBlob(idOf("payload-Z"), BlobSource::fromString("payload-Z")).ref;
        OperationForTest seed_op(*b);
        const auto head0 = (*seed_op).head(s0->layout().blobKey(id), Retry::once());
        ASSERT_TRUE(head0.has_value());
        t0 = head0->etag;
        build0->abandon();
    }

    /// 2. Condemn (Blob, hash(Z), t0) — object still PRESENT (GC condemned but not yet deleted).
    DB::Cas::Layout layout("p");
    const String blob_key = layout.blobKey(id);
    /// v3: condemn via the per-hash meta (the writer's freshness point-read), object still PRESENT.
    DB::Cas::tests::plantIntentForCurrentBody(*b, layout, DB::Cas::tests::legacyMetaTestRef(u128Of("payload-Z")));
    {
        OperationForTest raw_op(*b);
        ASSERT_TRUE((*raw_op).head(blob_key, Retry::once()).has_value()) << "blob must be PRESENT for the condemned-present path";
    }

    /// 3. Open a fresh Pool, counting GETs of the blob key from here.
    const uint64_t blob_gets_before = b->getCount(blob_key);
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    auto build = precommittedBuildForPayload(
        s, RootNamespace{"srv1/condemned-present"}, "part", "payload-Z");

    /// 4. `putBlob` observes the condemned metadata and republishes from the held source without a GET.
    auto ref = build->putBlob(idOf("payload-Z"), BlobSource::fromString("payload-Z"));
    EXPECT_EQ(ref.ref, id);
    EXPECT_EQ(b->getCount(blob_key) - blob_gets_before, 0u) << "INV-1: putBlob must not GET the condemned object";

    OperationForTest raw_op(*b);
    const auto hr = (*raw_op).head(blob_key, Retry::once());
    ASSERT_TRUE(hr.has_value());
    EXPECT_NE(tokenText(hr->etag), tokenText(*t0)) << "condemned incarnation must be displaced by a fresh token";
    const auto raw = (*raw_op).read(blob_key, Retry::once());
    ASSERT_TRUE(raw.has_value());
    const auto hdr = decodeEnvelopeHeader(raw->bytes, raw->bytes.size(), ObjectKind::Blob);
    EXPECT_EQ(raw->bytes.substr(hdr.header_len), "payload-Z");
}

TEST(CASPartWriteTxn, PromoteTrustsAdoptedLeafNoProbeManifestTrust)
{
    /// §4 manifest-trust: a committed-source adoptEvidence leaf is TRUSTED at the promote gate — the live
    /// source pins the blob (in-degree >= 1, not condemnable) and this build's precommit edge is durable,
    /// so promote publishes with NO per-file HEAD (presence) and NO loadMeta GET (the condemned point-read)
    /// and NO copy-forward. The durable manifest edge is the liveness evidence. A CountingBackend proves zero probes on the blob key and the blob-meta key.
    auto counting = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto s = Pool::open(counting, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const RootNamespace ns{"srv1/tbl"};

    /// A committed-source blob lives in the shared pool (seeded via a throwaway build on the same store).
    {
        const RootNamespace seed_ns{"srv1/trusted-seed"};
        auto seed = startBuildFor(s, seed_ns, "part");
        const ManifestId seed_manifest = durablyPrecommit(
            seed,
            seed_ns,
            "part",
            {blobManifestEntryStreaming("data.bin", "payload-TR")});
        seed->putBlob(streamRefOf("payload-TR"), BlobSource::fromString("payload-TR"));
        seed->promote(seed_ns, "part", seed->buildId(), seed_manifest);
    }
    const String blob_key = s->layout().blobKey(streamRefOf("payload-TR"));
    const String meta_key = s->layout().blobMetaKey(streamRefOf("payload-TR"));

    auto build = startBuildFor(s, ns, "part_1");
    const ManifestEntry entry = blobManifestEntryStreaming("data.bin", "payload-TR");
    build->adoptEvidence(entry);
    EXPECT_EQ(build->dependencyProof(entry.ref), BlobDependencyProof::TrustedManifest);
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, "part_1", id);

    const uint64_t head_before = counting->headCount(blob_key);
    const uint64_t meta_get_before = counting->getCount(meta_key);

    build->promote(ns, "part_1", build->buildId(), id);

    EXPECT_TRUE(s->resolveRef(ns, "part_1").has_value());
    EXPECT_EQ(counting->headCount(blob_key) - head_before, 0u) << "trust must not HEAD the adopted blob";
    EXPECT_EQ(counting->getCount(meta_key) - meta_get_before, 0u) << "trust must not loadMeta the adopted blob";
}

/// The setup of `PromoteTrustsAdoptedLeafNoProbeManifestTrust`: a trusted leaf costs no blob or intent request at all.
TEST(CASRequestMetrics, TrustedAdoptionSendsNoBlobRequests)
{
    const auto requests_of = [](CasObject object)
    {
        double sum = 0;
        for (size_t request = 0; request <= static_cast<size_t>(CasRequest::List); ++request)
            for (size_t outcome = 0; outcome <= static_cast<size_t>(CasRequestOutcome::Error); ++outcome)
                sum += casRequestCount(object, static_cast<CasRequest>(request), static_cast<CasRequestOutcome>(outcome));
        return sum;
    };
    const auto blob_requests = [&] { return requests_of(CasObject::Blob); };

    auto counting = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto s = Pool::open(counting, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const RootNamespace ns{"srv1/tbl"};
    const double seed_before = blob_requests();
    {
        const RootNamespace seed_ns{"srv1/trusted-seed"};
        auto seed = startBuildFor(s, seed_ns, "part");
        const ManifestId seed_manifest = durablyPrecommit(
            seed,
            seed_ns,
            "part",
            {blobManifestEntryStreaming("data.bin", "payload-TR")});
        seed->putBlob(streamRefOf("payload-TR"), BlobSource::fromString("payload-TR"));
        seed->promote(seed_ns, "part", seed->buildId(), seed_manifest);
    }
    ASSERT_GT(blob_requests() - seed_before, 0) << "positive control: the seed's own publication is counted";

    auto build = startBuildFor(s, ns, "part_1");
    const ManifestEntry entry = blobManifestEntryStreaming("data.bin", "payload-TR");
    build->adoptEvidence(entry);
    ASSERT_EQ(build->dependencyProof(entry.ref), BlobDependencyProof::TrustedManifest);
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, "part_1", id);

    const double blob_before = blob_requests();
    const double intent_before = requests_of(CasObject::Intent);

    build->promote(ns, "part_1", build->buildId(), id);

    ASSERT_TRUE(s->resolveRef(ns, "part_1").has_value());
    EXPECT_EQ(blob_requests() - blob_before, 0);
    EXPECT_EQ(requests_of(CasObject::Intent) - intent_before, 0);
}

TEST(CASPartWriteTxn, PromotionAcceptsBothDependencyProofs)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/proof-promotion"};

    /// Seed the committed-source body used by the trusted-manifest branch.
    {
        publishOneBlobPart(
            s, RootNamespace{"srv1/proof-promotion-seed"}, "part", "data.bin", "trusted-body");
    }

    auto build = startBuildFor(s, ns, "part_1");
    const ManifestEntry materialized = blobManifestEntry("data.bin", "materialized-body");
    const ManifestEntry trusted = blobManifestEntry("data.cmrk3", "trusted-body");
    const ManifestId id = build->stageManifest({materialized, trusted});
    build->precommitAdd(ns, "part_1", id);

    build->putBlob(materialized.ref, BlobSource::fromString("materialized-body"));
    build->adoptEvidence(trusted);
    ASSERT_EQ(build->dependencyProof(materialized.ref), BlobDependencyProof::Materialized);
    ASSERT_EQ(build->dependencyProof(trusted.ref), BlobDependencyProof::TrustedManifest);

    EXPECT_NO_THROW(build->promote(ns, "part_1", build->buildId(), id));
    EXPECT_TRUE(s->resolveRef(ns, "part_1").has_value());
}

TEST(CASPartWriteTxn, InvalidDependencyProofFailsClosed)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/invalid-proof"};
    auto build = startBuildFor(s, ns, "part_1");

    const ManifestEntry entry = blobManifestEntry("data.bin", "invalid-proof-body");
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, "part_1", id);

    BlobUploadResult invalid{
        entry.ref,
        BlobDepRecord{ObjectKind::Blob, static_cast<BlobDependencyProof>(2), entry.blob_size},
        BlobUploadDiagnostics{
            BlobMaterializationAction::Published,
            BlobPublicationReason::Absent,
            BlobPublicationTransport::Streaming}};
    build->mergeBlobUploadResults(std::span<const BlobUploadResult>(&invalid, 1));

    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->promote(ns, "part_1", build->buildId(), id);
        },
        "unnamed dependency proof");
}

TEST(CASPartWriteTxn, PromoteTrustsAdoptedLeafEvenIfBackendRaced)
{
    /// §4 manifest-trust trade-off (D4 relink interserver-trust model): a committed-source adopted leaf is
    /// published WITHOUT a presence probe. Even if the pool object raced to absent between adopt and
    /// promote, promote does NOT re-observe it — the ref publishes. A genuinely-absent adopted blob is an
    /// invariant violation detected by fsck (or an actual body GET on read), not caught at the promote gate.
    /// This is the deliberate reduction from the pre-§4 "absent adopted leaf => ABORTED at gate".
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};

    /// Seed X, adopt it, then delete it out from under the build (a landed GC delete in the adopt->promote
    /// window). The pre-§4 gate HEADed X, found it absent, and threw ABORTED; §4 trusts the durable edge.
    {
        const RootNamespace seed_ns{"srv1/race-seed"};
        auto seed = startBuildFor(s, seed_ns, "part");
        const ManifestId seed_manifest = durablyPrecommit(
            seed,
            seed_ns,
            "part",
            {blobManifestEntryStreaming("data.bin", "payload-RACE")});
        seed->putBlob(streamRefOf("payload-RACE"), BlobSource::fromString("payload-RACE"));
        seed->promote(seed_ns, "part", seed->buildId(), seed_manifest);
    }
    const String blob_key = s->layout().blobKey(streamRefOf("payload-RACE"));
    OperationForTest op(*b);
    const auto head0 = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(head0.has_value());
    const Etag t0 = head0->etag;

    auto build = startBuildFor(s, ns, "part_1");
    const ManifestEntry entry = blobManifestEntryStreaming("data.bin", "payload-RACE");
    build->adoptEvidence(entry);
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, "part_1", id);

    ASSERT_EQ((*op).remove(blob_key, t0, Retry::once()), Removal::Removed);
    ASSERT_FALSE((*op).head(blob_key, Retry::once()).has_value());

    EXPECT_NO_THROW(build->promote(ns, "part_1", build->buildId(), id));
    EXPECT_TRUE(s->resolveRef(ns, "part_1").has_value());
}

TEST(CASPartWriteTxn, PromoteSwallowsPostDurableEventSinkFailure)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");

    ManifestEntry entry;
    entry.path = "data.bin";
    entry.placement = EntryPlacement::Inline;
    entry.ref = idOf("payload");
    entry.blob_size = 7;
    entry.inline_bytes = "payload";
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, "part_1", id);

    /// UNKNOWN_EXCEPTION (not LOGICAL_ERROR): this simulates an arbitrary observer/sink callback
    /// failing, not a CAS invariant violation -- LOGICAL_ERROR would abort the whole process under
    /// debug/sanitizer builds instead of behaving like a catchable exception.
    s->setEventSink([](const CasEvent & e)
    {
        if (e.event_type == CasLogEventType::RefPublish)
            throw DB::Exception(DB::ErrorCodes::UNKNOWN_EXCEPTION, "injected post-durable event sink failure");
    });

    EXPECT_NO_THROW(build->promote(ns, "part_1", build->buildId(), id));
    const auto resolved = s->resolveRef(ns, "part_1");
    ASSERT_TRUE(resolved);
    EXPECT_EQ(resolved->manifest_id, id);
    s->setEventSink(nullptr);
}

TEST(CASPartWriteTxn, MissingDependencyProofFailsClosed)
{
    /// A manifest blob leaf with NO recorded dep (a staging-bug shape: neither putBlob nor adoptEvidence
    /// recorded it) must fail closed at the promote gate because neither accepted proof exists, so §4
    /// never silently publishes it. Under manifest-trust there is NO per-file
    /// probe, so the fail-closed is a LOGICAL_ERROR decided from the dep set alone — it fires regardless of
    /// the pool blob's presence/condemnation (here the blob is even condemned, but that is never observed).
    /// The no-dep shape is reachable through the public build API (stageManifest names the leaf without any
    /// dep having been recorded), so no test accessor for the private predicate is needed.
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};

    /// X exists (streaming-keyed) but THIS build records NO dep for it (no putBlob, no adoptEvidence).
    {
        const RootNamespace seed_ns{"srv1/missing-proof-seed"};
        auto seed = startBuildFor(s, seed_ns, "part");
        const ManifestId seed_manifest = durablyPrecommit(
            seed,
            seed_ns,
            "part",
            {blobManifestEntryStreaming("data.bin", "payload-NODEP")});
        seed->putBlob(streamRefOf("payload-NODEP"), BlobSource::fromString("payload-NODEP"));
        seed->promote(seed_ns, "part", seed->buildId(), seed_manifest);
    }
    const String blob_key = s->layout().blobKey(streamRefOf("payload-NODEP"));
    OperationForTest op(*b);
    const auto head0 = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(head0.has_value());
    const Etag t0 = head0->etag;

    auto build = startBuildFor(s, ns, "part_1");
    const ManifestEntry entry = blobManifestEntryStreaming("data.bin", "payload-NODEP");
    /// NB: no `adoptEvidence` call — dependencies stay empty for this hash.
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, "part_1", id);

    /// Condemn X (present) via the meta — under §4 the gate never point-reads it (no probe on a non-trusted
    /// leaf), so this only confirms the fail-closed does not depend on the leaf being clean.
    DB::Cas::tests::plantIntentForCurrentBody(*b, s->layout(), DB::Cas::tests::legacyMetaTestRef(hexToU128(streamingHexOf("payload-NODEP"))));

    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->promote(ns, "part_1", build->buildId(), id);
        },
        "no dependency proof");
    EXPECT_FALSE(s->resolveRef(ns, "part_1").has_value());
    /// The pool blob was never touched (no probe, no displacement).
    const auto head1 = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(head1.has_value());
    EXPECT_EQ(tokenText(head1->etag), tokenText(t0));
}

TEST(CASPartWriteTxn, PromoteRevalidatesBlobPresenceFailClosed)
{
    /// Port of the old W-TREE-BUILD bottom-up enforcement (PutTreeEnforcesBottomUp): the surviving
    /// "a committed ref never names a missing dependency" invariant. In the part-manifest model
    /// stageManifest does not validate its entries' bodies. §4 manifest-trust: the fail-closed authority at
    /// the promote gate is now the DEP SET, not a backend HEAD — a leaf named by the manifest with NO
    /// dependency proof (neither `putBlob` nor `adoptEvidence` recorded one) is a staging bug and fails
    /// closed with LOGICAL_ERROR (a real write always records a dep for every leaf). No per-file probe.
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};

    /// Stage + precommit a manifest naming a blob hash that was NEVER uploaded (no dep recorded).
    auto build = startBuildFor(s, ns, "part_1");
    const ManifestId mid = build->stageManifest({blobManifestEntry("data.bin", "never-uploaded")});
    build->precommitAdd(ns, "part_1", mid);

    /// Promotion must fail closed because the leaf has no dependency proof. No ref is committed.
    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->promote(ns, "part_1", build->buildId(), mid);
        },
        "no dependency proof");
    EXPECT_FALSE(s->resolveRef(ns, "part_1").has_value());

    /// After uploading the blob, a fresh build's promote succeeds — the same manifest content is now
    /// fully present.
    auto build2 = startBuildFor(s, ns, "part_1");
    const ManifestId mid2 = build2->stageManifest({blobManifestEntry("data.bin", "never-uploaded")});
    build2->precommitAdd(ns, "part_1", mid2);
    build2->putBlob(idOf("never-uploaded"), BlobSource::fromString("never-uploaded"));
    EXPECT_NO_THROW(build2->promote(ns, "part_1", build2->buildId(), mid2));
    EXPECT_TRUE(s->resolveRef(ns, "part_1").has_value());
}

TEST(CASPartWriteTxn, AdoptEvidenceRecordsTrustedManifestProof)
{
    /// Port of AdoptFromTreeRecordsEvidence. `adoptEvidence` records `TrustedManifest` directly
    /// from a resolved `ManifestEntry`; a Blob entry has a proof, while an Inline entry
    /// records nothing. §4: whether the dep is a committed-source adopt vs absent (adopted vs no-dep) is
    /// asserted end-to-end at the promote gate by PromoteTrustsAdoptedLeafNoProbeManifestTrust (positive:
    /// adopted leaf ⇒ trusted, no probe) and PromoteCondemnedLeafWithoutDepAbortsFailClosed (negative
    /// control: no dep ⇒ fail closed, LOGICAL_ERROR).
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    auto build = s->beginPartWrite({});

    const ManifestEntry adopted = blobManifestEntry("data.bin", "source-blob");
    build->adoptEvidence(adopted);
    EXPECT_EQ(build->dependencyProof(adopted.ref), BlobDependencyProof::TrustedManifest);

    /// An Inline entry references no standalone object and records no proof.
    ManifestEntry inline_entry;
    inline_entry.path = "small";
    inline_entry.placement = EntryPlacement::Inline;
    inline_entry.inline_bytes = "abc";
    build->adoptEvidence(inline_entry);
    EXPECT_EQ(build->dependencyProof(idOf("abc")), std::nullopt);
}

TEST(CASPartWriteTxn, AbandonRemovesStagedDebrisAndDisables)
{
    /// Port of AbandonLeavesDebrisAndDisables to the new abandon semantics (CasPartWriteTxn.cpp abandon):
    /// abandon best-effort exact-token-DELETEs this build's STAGED manifest debris, leaves blob bodies
    /// (full GC's job via min_active_build_sequence), and disables the build (further ops throw via requireAlive).
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "ref");

    const ManifestId owner = build->stageManifest({blobManifestEntry("owner", "kept")});
    build->precommitAdd(ns, "ref", owner);
    auto blob_ref = build->putBlob(idOf("kept"), BlobSource::fromString("kept"));
    const ManifestId mid = build->stageManifest({blobManifestEntry("f", "kept")});

    /// The staged manifest body and the blob are present before abandon.
    OperationForTest op(*b);
    EXPECT_TRUE((*op).head(s->layout().blobKey(blob_ref.ref), Retry::once()).has_value());
    EXPECT_TRUE((*op).head(s->layout().manifestKey(mid), Retry::once()).has_value());

    build->abandon();

    /// Blob stays (debris — full GC reclaims it). The staged manifest debris is best-effort cleaned now.
    EXPECT_TRUE((*op).head(s->layout().blobKey(blob_ref.ref), Retry::once()).has_value());
    EXPECT_FALSE((*op).head(s->layout().manifestKey(mid), Retry::once()).has_value())
        << "abandon must best-effort delete this build's staged manifest debris";

    /// Further operations throw via requireAlive.
    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->putBlob(idOf("after"), BlobSource::fromString("after"));
        },
        "has been abandoned");
    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->stageManifest({blobManifestEntry("g", "kept")});
        },
        "has been abandoned");
    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->precommitAdd(ns, "ref", mid);
        },
        "has been abandoned");
}

TEST(CASPartWriteTxn, PublishHappyPathRoundTrip)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");

    const ManifestId id = build->stageManifest({blobManifestEntry("data.bin", "hello world")});
    build->precommitAdd(ns, "part_1", id);
    auto blob = build->putBlob(idOf("hello world"), BlobSource::fromString("hello world"));
    EXPECT_EQ(blob.size, 11u);

    build->promote(ns, "part_1", build->buildId(), id);

    auto r = s->resolveRef(ns, "part_1");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->manifest_id, id);

    /// Read the manifest back and locate its single blob leaf.
    const PartManifest manifest = s->readManifest(id);
    ASSERT_EQ(manifest.entries.size(), 1u);
    const auto * entry = findEntry(manifest.entries, "data.bin");
    ASSERT_TRUE(entry != nullptr);
    const auto loc = s->locate(*entry);
    /// The located window of the blob object, sliced by the test: the seam reads whole objects.
    OperationForTest op(*b);
    auto got = (*op).read(loc.key, Retry::once());
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->bytes.substr(static_cast<size_t>(loc.offset), static_cast<size_t>(loc.length)), "hello world");
}

TEST(CASPartWriteTxn, PromoteCrossNamespaceManifestFailsClosed)
{
    /// Port of PublishRequiresTreeInDepSet. The W-DEP-SET "root must be a built/adopted dep" authority
    /// is gone (the tree object model it guarded is gone); the surviving fail-closed authority that
    /// refuses an inconsistent commit target is the namespace consistency check in precommitAdd/promote
    /// (CasPartWriteTxn.cpp): a manifest whose root_namespace != the target namespace is a bug ⇒ LOGICAL_ERROR.
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    const RootNamespace other_ns{"srv1/other"};

    auto build = startBuildFor(s, ns, "part_1");
    /// The manifest is minted in `ns` (derived from intended_ref). Promoting/precommitting it into a
    /// DIFFERENT namespace must fail closed.
    const ManifestId id = build->stageManifest({blobManifestEntry("data.bin", "hello world")});

    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->precommitAdd(other_ns, "part_1", id);
        },
        "precommitAdd: manifest namespace");
    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->promote(other_ns, "part_1", build->buildId(), id);
        },
        "promote: manifest namespace");
}

/// (CASPartWriteTxn.PublishOwnThreadConflictRetries was removed with the legacy mutable ref-shard lane: it
/// injected a Conflict on the promote's shard `casPut` and asserted the shard re-read/retry. The ref model
/// has no shard CAS -- promote appends a write-once ref-log object via `putIfAbsentControlled`, and an
/// uncertain create is resolved by exact-key observation, covered by the ref-writer uncertain-result tests
/// (`gtest_cas_ref_writer.cpp`), not a CAS retry.)

TEST(CASPartWriteTxn, PublishIntoSecondNamespaceSameBlob)
{
    /// Port of PublishIntoSecondNamespaceSameTree. A part manifest is single-owner and namespace-qualified
    /// (precommitAdd/promote enforce id.root_namespace == target_ns), so the SAME ManifestId cannot be
    /// published into two namespaces — each namespace gets its OWN manifest. The invariant the original
    /// test protected is preserved at the BLOB plane: the shared blob is uploaded ONCE and adopted by the
    /// second build (its token is unchanged after the second publish).
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns1{"srv1/tbl"};
    const RootNamespace ns2{"srv1/tbl/detached"};

    /// First build publishes part_1 in ns1, uploading the blob.
    auto build1 = startBuildFor(s, ns1, "part_1");
    const ManifestId id1 = build1->stageManifest({blobManifestEntry("data.bin", "hello world")});
    build1->precommitAdd(ns1, "part_1", id1);
    auto blob = build1->putBlob(idOf("hello world"), BlobSource::fromString("hello world"));
    const String blob_key = s->layout().blobKey(blob.ref);
    OperationForTest op(*b);
    const auto blob_head0 = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(blob_head0.has_value());
    const Etag blob_token = blob_head0->etag;
    build1->promote(ns1, "part_1", build1->buildId(), id1);

    /// Second build publishes part_1 in ns2 referencing the SAME blob: putBlob dedup-hits and ADOPTS the
    /// present incarnation (no re-upload), so the blob token is unchanged. Wiring order
    /// (EDGE-BEFORE-OBSERVE): stageManifest -> precommitAdd -> putBlob -> promote.
    auto build2 = startBuildFor(s, ns2, "part_1");
    const ManifestId id2 = build2->stageManifest({blobManifestEntry("data.bin", "hello world")});
    build2->precommitAdd(ns2, "part_1", id2);
    build2->putBlob(idOf("hello world"), BlobSource::fromString("hello world"));
    build2->promote(ns2, "part_1", build2->buildId(), id2);

    auto r1 = s->resolveRef(ns1, "part_1");
    auto r2 = s->resolveRef(ns2, "part_1");
    ASSERT_TRUE(r1.has_value());
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(r1->manifest_id, id1);
    EXPECT_EQ(r2->manifest_id, id2);

    /// The blob object was uploaded once: its token is unchanged after both publishes.
    const auto blob_head1 = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(blob_head1.has_value());
    EXPECT_EQ(tokenText(blob_head1->etag), tokenText(blob_token));
}

/// Task 10: refs are no longer sharded (one whole-table cache per namespace, spec §Table State), so
/// there is no more "same shard" CAS-conflict-retry to force — two builds publishing into the SAME
/// TABLE now serialize through the append lane's per-namespace batching queue instead (exercised by
/// gtest_cas_ref_writer.cpp's co-batch/queue tests). What remains a real regression to guard is the
/// end-to-end outcome: two builds publishing distinct refs into one namespace both land correctly.
TEST(CASPartWriteTxn, TwoBuildsPublishToSameNamespaceBothLand)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    const String ref1 = "a";
    const String ref2 = "b";

    auto build_a = startBuildFor(s, ns, ref1);
    const ManifestId id_a = build_a->stageManifest({blobManifestEntry("data.bin", "content-a")});
    build_a->precommitAdd(ns, ref1, id_a);
    build_a->putBlob(idOf("content-a"), BlobSource::fromString("content-a"));
    build_a->promote(ns, ref1, build_a->buildId(), id_a);

    auto build_b = startBuildFor(s, ns, ref2);
    const ManifestId id_b = build_b->stageManifest({blobManifestEntry("data.bin", "content-b")});
    build_b->precommitAdd(ns, ref2, id_b);
    build_b->putBlob(idOf("content-b"), BlobSource::fromString("content-b"));
    build_b->promote(ns, ref2, build_b->buildId(), id_b);

    auto r1 = s->resolveRef(ns, ref1);
    auto r2 = s->resolveRef(ns, ref2);
    ASSERT_TRUE(r1.has_value());
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(r1->manifest_id, id_a);
    EXPECT_EQ(r2->manifest_id, id_b);
    EXPECT_EQ(s->listRefs(ns).size(), 2u);
}

TEST(CASPartWriteTxn, FirstPublishMakesNamespaceDiscoverable)
{
    /// After Task 4 the registry is deleted; the first publication admits the namespace to the
    /// authoritative catalog before appending its stream record.
    auto b = std::make_shared<InMemoryBackend>();
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const RootNamespace ns{"srv9/fresh"};

    EXPECT_TRUE(s->listNamespaces("").namespaces.empty());
    publishOneBlobPart(s, ns, "part_1", "f", "reg-payload");

    /// The namespace is now discoverable from the catalog -- no registry write needed.
    const auto all = s->listNamespaces("").namespaces;
    ASSERT_EQ(all.size(), 1u);
    EXPECT_EQ(all[0], "srv9/fresh");
}

TEST(CASPartWriteTxn, AdoptEvidenceRecordsTrustedManifestDependencyProofWithoutIO)
{
    /// B188: `adoptEvidence` records `TrustedManifest` from an already resolved `ManifestEntry`
    /// WITHOUT any backend call (no HEAD, no GET, no PUT).
    ///
    /// Two behavioural assertions:
    ///   1. No backend op fires during adoptEvidence (counted by `CountingBackend`).
    ///   2. The recorded dependency proof is `TrustedManifest`.

    auto counting = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto s = Pool::open(counting, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    auto build = s->beginPartWrite({});

    /// A Blob ManifestEntry. adoptEvidence is called on a hand-crafted entry — that IS the B188 interface.
    const ManifestEntry entry = blobManifestEntry("b188.bin", "b188-content");

    /// Reset the counters after Pool::open (which may HEAD/GET gc/server-roots etc. during startup).
    counting->resetCounts();

    /// adoptEvidence — must record the dep WITHOUT touching the backend.
    EXPECT_NO_THROW(build->adoptEvidence(entry));
    EXPECT_EQ(counting->headTotal(), 0u) << "adoptEvidence must not HEAD the backend";
    EXPECT_EQ(counting->writeTotal() + counting->publishTotal(), 0u) << "adoptEvidence must not PUT to the backend";
    EXPECT_EQ(counting->getTotal(), 0u) << "adoptEvidence must not GET from the backend";

    /// The dep is recorded as trusted manifest evidence; the no-backend-op counts above are the B188
    /// contract's primary guard.
    EXPECT_EQ(build->dependencyProof(entry.ref), BlobDependencyProof::TrustedManifest);

    /// Inline entry: adoptEvidence records nothing (Inline has no standalone object) and no backend op.
    ManifestEntry inline_entry;
    inline_entry.path = "small";
    inline_entry.placement = EntryPlacement::Inline;
    inline_entry.inline_bytes = "xy";
    EXPECT_NO_THROW(build->adoptEvidence(inline_entry));
    EXPECT_EQ(counting->headTotal(), 0u);
    EXPECT_EQ(counting->writeTotal() + counting->publishTotal(), 0u);
    EXPECT_EQ(counting->getTotal(), 0u);
    EXPECT_EQ(build->dependencyProof(idOf("xy")), std::nullopt);
}

TEST(CASPartWriteTxn, ConvergesUnderProductiveGc)
{
    /// B167/B171 LIVENESS — the re-upload/condemn livelock, now closed by the build-root precommit edge.
    ///
    /// THE BUG (before the fix): a blob H was referenced, dropped, and GC-condemned (everEdged ∧ InDeg=0,
    /// condemned in the retire view). A NEW build dedup-HITS H by content and must re-upload it from
    /// source — it re-streams a FRESH incarnation of H. But the productive GC, re-deriving H as a
    /// zero-in-degree candidate every round, kept RE-CONDEMNING and exact-token-DELETING that fresh
    /// incarnation in the build's upload→commit window. The build never converged → livelock.
    ///
    /// THE FIX (B171): protection is the build-root PRECOMMIT EDGE. PartWriteTxn B precommits its manifest (naming
    /// H) BEFORE the adversarial loop, so the GC fold lifts H to in-degree ≥ 1 — H is never even a
    /// zero-in-degree candidate and is SPARED every round until B promotes (the committed ref then pins H).
    ///
    /// FORM: full adversarial loop. A real Gc drives complete runRegularRound rounds against the same
    /// pool while build B holds an active watermark covering H's incarnation. We assert H is SPARED
    /// every round and that B promotes within a BOUNDED number of GC rounds, after which H reads back.
    auto b = std::make_shared<InMemoryBackend>();
    const RootNamespace ns{"srv1/tbl"};

    PoolConfig cfg;
    cfg.pool_prefix = "p";
    cfg.server_root_id = "test";
    cfg.server_id = UInt128(0xAB);
    cfg.background_watermark = false;
    const String content = "shared-content";

    /// 1. PartWriteTxn A creates H ("shared-content"), publishes a part referencing it, then drops the ref.
    ///    Capture H's first incarnation token so we can condemn exactly it.
    BlobRef h;
    PersistedEtag h_token0;
    {
        auto s0 = Pool::open(b, cfg);
        publishOneBlobPart(s0, ns, "part_1", "f", content);
        h = idOf(content);
        CasOperation op0 = s0->mountRequests().admit();
        const auto seeded = op0.head(s0->layout().blobKey(h), Retry::standard());
        ASSERT_TRUE(seeded.has_value());
        h_token0 = PersistedEtag::capture(seeded->etag);
        s0->dropRef(ns, "part_1");
    }

    /// 2. Condemn (Blob, H, h_token0): `injectRetire` seeds the LEDGER (a real round's later settle/spare
    ///    of h_token0 rides this entry — the adversarial loop below still exercises that), and v3's
    ///    `condemnMeta` seeds the per-hash META (the writer's condemned decision is now a point-read of
    ///    it, not the retire-view — Task 3). `publishOneBlobPart` already created H's meta as Clean, so
    ///    condemnMeta's read-modify-CAS finds it. Together these reproduce exactly what a real GC condemn
    ///    now writes (Task 5), without driving a full round just to observe H at in-degree 0.
    DB::Cas::Layout layout("p");
    injectRetire(*b, layout, /*round*/ 1, /*shard*/ 0,
        {RetiredEntry{.kind = ObjectKind::Blob, .ref = DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(content))}, .token = h_token0,
                      .size = content.size()}});
    DB::Cas::tests::plantIntentForCurrentBody(*b, layout, DB::Cas::tests::legacyMetaTestRef(u128Of(content)));

    /// 3. Open the live Pool and start build B. B observes condemned H and republishes from
    ///    its own source through `putBlob`: a fresh incarnation, a NEW token. B stays ACTIVE for
    ///    the whole adversarial loop — its build_seq is never retired below.
    auto s = Pool::open(b, cfg);
    const String blob_key = s->layout().blobKey(h);
    auto build_b = startBuildFor(s, ns, "part_2");

    /// Establish the reachability edge before observing/replacing H.
    const ManifestId mid_b = build_b->stageManifest({blobManifestEntry("f", content)});
    build_b->precommitAdd(ns, "part_2", mid_b);

    /// B190: use `putBlob` (holds source bytes). It detects the condemned observation and publishes
    /// unconditionally — no GET of the dying object.
    const auto ref_b = build_b->putBlob(h, BlobSource::fromString(content));
    ASSERT_EQ(ref_b.ref, h);

    CasOperation reupload_op = s->mountRequests().admit();
    const auto after_reupload = reupload_op.head(blob_key, Retry::standard());
    ASSERT_TRUE(after_reupload.has_value());
    EXPECT_FALSE(h_token0.matches(after_reupload->etag));   /// a genuinely fresh incarnation

    /// 4. THE ADVERSARIAL LOOP. A real, productive GC keeps trying to reclaim. It reclaims the now-
    ///    unreferenced part_1 manifest (build A's, UNprotected) but H stays pinned by B's PRECOMMIT edge
    ///    (in-degree ≥ 1), so H is never even a zero-in-degree candidate. We drive far more rounds than B
    ///    needs to promote; H must survive ALL of them. Each round renews B's watermark so the crash
    ///    detector keeps judging B live.
    Gc gc(s, hexToU128("00000000000000000000000000000001"));
    constexpr int MAX_GC_ROUNDS = 8;

    const auto driveRoundAndAssertHSpared = [&](int round_no)
    {
        /// A LIVE server renews its watermark continuously. Renew once per GC round so B's watermark seq
        /// ADVANCES between rounds — that is precisely what distinguishes a live server from a crashed one
        /// (a frozen B would have its precommit reclaimed; an advancing seq keeps it).
        s->renewWatermarkOnce();
        gc.runRegularRound();
        OperationForTest op(*b);
        const auto hr = (*op).head(blob_key, Retry::once());
        ASSERT_TRUE(hr.has_value()) << "H was deleted by GC at round " << round_no
                               << " despite being pinned by the live build B's precommit (B167 livelock would do this)";
        const auto raw = (*op).read(blob_key, Retry::once());
        ASSERT_TRUE(raw.has_value());
        const auto hdr = decodeEnvelopeHeader(raw->bytes, raw->bytes.size(), ObjectKind::Blob);
        EXPECT_EQ(raw->bytes.substr(hdr.header_len), content)
            << "H's content was lost/corrupted at round " << round_no;
    };

    /// Phase 1 — the livelock window. H is referenced by NO committed TABLE ref (B has not promoted yet)
    /// but IS named by B's precommit, so the build-root fold lifts it to in-degree ≥ 1. Drive several
    /// full rounds; the precommit edge must SPARE H's fresh incarnation every round.
    int rounds_run = 0;
    constexpr int PRE_PUBLISH_ROUNDS = 4;
    for (int i = 0; i < PRE_PUBLISH_ROUNDS; ++i)
    {
        driveRoundAndAssertHSpared(++rounds_run);
        if (::testing::Test::HasFatalFailure())
            return;
    }

    /// Phase 2 — converge. With H still alive (spared through the whole window), build B promotes a part
    /// referencing it. The promote gate sees H present + live (fresh incarnation uploaded above), so it
    /// commits. This MUST succeed — the build converges in bounded steps.
    build_b->promote(ns, "part_2", build_b->buildId(), mid_b);
    const bool published = true;

    /// Phase 3 — keep the GC hammering after promote. H is now pinned by the committed ref's manifest
    /// edge; the GC must keep sparing it as a genuinely-reachable node.
    while (rounds_run < MAX_GC_ROUNDS)
    {
        driveRoundAndAssertHSpared(++rounds_run);
        if (::testing::Test::HasFatalFailure())
            return;
    }

    /// 6. ASSERT convergence: promote SUCCEEDED within the bounded budget, and H reads back intact.
    ASSERT_TRUE(published) << "build B never published — the B167 livelock is back";
    EXPECT_LE(rounds_run, MAX_GC_ROUNDS);

    const auto resolved = s->resolveRef(ns, "part_2");
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(resolved->manifest_id, mid_b);

    const PartManifest manifest = s->readManifest(mid_b);
    ASSERT_EQ(manifest.entries.size(), 1u);
    const auto * entry = findEntry(manifest.entries, "f");
    ASSERT_TRUE(entry != nullptr);
    const auto loc = s->locate(*entry);
    OperationForTest op(*b);
    const auto got = (*op).read(loc.key, Retry::once());
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->bytes.substr(static_cast<size_t>(loc.offset), static_cast<size_t>(loc.length)), content);
}

/// BUG 1 (WPromote owner==bld): promote is a PURE owner MOVE (Δ=0 — it restores no blob in-degree). The
/// TLA+ `WPromote` requires the precommit to STILL be the live owner of the ref before the move (`owner[m]
/// = bld`). If the precommit was removed/reclaimed (an abandon or GC reclaim appended a removal event), a
/// Δ=0 move would re-publish a committed ref over blobs whose in-degree was already decremented to 0 — GC
/// then deletes them ⇒ a reachable committed manifest with dangling blobs (INV_NO_DANGLE violation).
/// promote MUST fail closed (ABORTED) unless the precommit is the current live owner binding of the ref.
TEST(CASPartWriteTxn, PromoteFailsClosedWhenPrecommitNoLongerLiveOwner)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");

    const ManifestId id = build->stageManifest({blobManifestEntry("data.bin", "hello world")});
    build->precommitAdd(ns, "part_1", id);
    build->putBlob(idOf("hello world"), BlobSource::fromString("hello world"));

    /// Make the precommit NO LONGER the live owner: append an exact precommit-removal ref-log
    /// transaction exactly as an abandon / GC reclaim would (spec §Remove Precommit) -- via the SAME
    /// public append lane a real abandon/reclaim would use, simulating an external actor this build
    /// object does not know about (not this build's own `abandon()`, which would also retire it and
    /// mask the "precommit no longer live" guard behind requireAlive()'s own rejection).
    s->appendRefOps(ns, MutationScope::ref("part_1"),
        [&](const RefTableState &) -> std::vector<RefOp>
        {
            RefOp op;
            op.kind = RefOpKind::OwnerTransition;
            op.old_binding = RefOwnerBinding{RefOwnerKind::Precommit, "part_1", id.ref};
            return {op};
        },
        RootMutationOrigin::Writer, RootMutationKind::Abandon);

    /// promote must fail closed: the precommit is no longer the live owner, so a Δ=0 move would dangle.
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR,
        [&] { build->promote(ns, "part_1", build->buildId(), id); });
    /// No ref committed.
    EXPECT_FALSE(s->resolveRef(ns, "part_1").has_value());
}

/// BUG 1 happy path: a promote whose precommit is STILL the live owner succeeds (the guard must not
/// reject the normal commit). Distinct from PublishHappyPathRoundTrip in that it pins the WPromote guard.
TEST(CASPartWriteTxn, PromoteSucceedsWhenPrecommitIsLiveOwner)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");

    const ManifestId id = build->stageManifest({blobManifestEntry("data.bin", "hello world")});
    build->precommitAdd(ns, "part_1", id);
    build->putBlob(idOf("hello world"), BlobSource::fromString("hello world"));

    EXPECT_NO_THROW(build->promote(ns, "part_1", build->buildId(), id));
    ASSERT_TRUE(s->resolveRef(ns, "part_1").has_value());
    EXPECT_EQ(s->resolveRef(ns, "part_1")->manifest_id, id);
}

/// all-tree-part-files Task 2 (TLA+ `WRepoint`):
/// `promote`'s existing unique-ref guard (BUG 1a) refuses to overwrite a committed ref naming a
/// DIFFERENT manifest -- correct for an ACCIDENTAL double-publish, but there is no way to perform an
/// INTENDED repoint (a standalone write/remove on an already-committed part) without it. `PublishPolicy::replace`
/// opts into exactly that: the guard's throw is skipped, and the committed-transition RefOp (old =
/// the currently-committed manifest, new = the incoming one) is appended in the SAME ref-log record as
/// the ordinary precommit->committed promotion -- the C++ realization of `WRepoint`'s one-event
/// old-binding/new-binding shape (Phase 0, task-1 gate). Without the flag, behavior is BYTE-IDENTICAL
/// to today (BUG 1a still fires).
TEST(CASPartWriteTxnRepoint, PromoteRepointsCommittedRef)
{
    auto b = std::make_shared<InMemoryBackend>();
    /// Heap-owned, not a plain local: `~Pool` emits terminate events into the sink, and a background
    /// publish can hold an extra `shared_from_this()` past this frame's return regardless of
    /// declaration order relative to the Pool, so a by-reference capture of a local would dangle.
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};

    /// Publish ref "part_1" -> M1 through the normal build path.
    auto build1 = startBuildFor(s, ns, "part_1");
    const ManifestId m1_id = build1->stageManifest({blobManifestEntry("data.bin", "m1")});
    build1->precommitAdd(ns, "part_1", m1_id);
    build1->putBlob(idOf("m1"), BlobSource::fromString("m1"));
    build1->promote(ns, "part_1", build1->buildId(), m1_id);
    ASSERT_TRUE(s->resolveRef(ns, "part_1").has_value());
    EXPECT_EQ(s->resolveRef(ns, "part_1")->manifest_id, m1_id);

    /// A second build stages M2 (one extra entry) onto the SAME ref.
    auto build2 = startBuildFor(s, ns, "part_1");
    const ManifestId m2_id = build2->stageManifest({blobManifestEntry("data.bin", "m2"), blobManifestEntry("extra.bin", "m2x")});
    build2->precommitAdd(ns, "part_1", m2_id);
    build2->putBlob(idOf("m2"), BlobSource::fromString("m2"));
    build2->putBlob(idOf("m2x"), BlobSource::fromString("m2x"));

    /// PublishPolicy::create (the default) -> NETWORK_ERROR (CAS write-retry-later), existing invariant
    /// untouched; M1 still resolves.
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR,
        [&] { build2->promote(ns, "part_1", build2->buildId(), m2_id); });
    EXPECT_EQ(s->resolveRef(ns, "part_1")->manifest_id, m1_id);

    /// The failed no-flag attempt threw BEFORE appendRefOps returned, so build2's precommit is still the
    /// live owner (no removal was appended) -- the SAME build/manifest can be retried with the flag.
    s->setEventSink([events](const CasEvent & e)
    {
        events->push(e);
    });
    EXPECT_NO_THROW(build2->promote(ns, "part_1", build2->buildId(), m2_id, PublishPolicy::replaceIfCurrent(m1_id.ref)));
    auto resolved = s->resolveRef(ns, "part_1");
    ASSERT_TRUE(resolved);
    EXPECT_EQ(resolved->manifest_id.ref, m2_id.ref);

    /// Every effective repoint is loud (spec §4): exactly one RefRepoint event, naming the ref and the
    /// old manifest it replaced.
    size_t repoint_events = 0;
    for (const CasEvent & e : events->snapshot())
        if (e.event_type == CasLogEventType::RefRepoint)
        {
            ++repoint_events;
            EXPECT_EQ(e.ref_name, "part_1");
            EXPECT_EQ(e.old_manifest_id, manifestRefDebugString(m1_id.ref));
        }
    EXPECT_EQ(repoint_events, 1u);
}

/// BUG 2 (WAbandonPrecommit; delete-after-sealed-decrements): once `precommitAdd` has made a manifest a
/// LIVE precommit owner input, `abandon` must NOT writer-delete its body. The TLA+ `WAbandonPrecommit`
/// appends a REMOVAL event (`old = precommit(build_id, final_ref, T)`, `new = none`) and NEVER deletes
/// the body — GC decrements the precommit's blob edges and deletes the body only after the decrement is
/// sealed. Writer-deleting a live precommit body strands GC's fold barrier (live precommit, missing body
/// → clamp forever) or loses the activating +1.
TEST(CASPartWriteTxn, AbandonAppendsPrecommitRemovalAndKeepsLivePrecommitBody)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");

    const ManifestId mid = build->stageManifest({blobManifestEntry("data.bin", "kept")});
    const String manifest_key = s->layout().manifestKey(mid);
    const UInt128 abandoned_build_id = build->buildId();
    build->precommitAdd(ns, "part_1", mid);
    build->putBlob(idOf("kept"), BlobSource::fromString("kept"));

    /// The precommit manifest body is present before abandon.
    OperationForTest op(*b);
    ASSERT_TRUE((*op).head(manifest_key, Retry::once()).has_value());

    build->abandon();

    /// (a) the LIVE precommit body must SURVIVE abandon (left for GC after the sealed decrement).
    EXPECT_TRUE((*op).head(manifest_key, Retry::once()).has_value())
        << "abandon must NOT writer-delete a live precommit body (delete-after-sealed-decrements)";

    /// (b) the exact precommit binding is gone (spec §Remove Precommit: an exact owner_transition
    /// removal, old=Precommit new=none). Proven black-box: a FRESH precommitAdd for the ref must
    /// succeed -- if abandon had failed to remove the exact binding, this would instead throw
    /// CORRUPTED_DATA ("add precommit ... already exists"). The probe manifest must be freshly staged
    /// BY `rebuild` itself rather than re-precommitting `mid` (which `build`, a different transaction,
    /// staged): A3 mint-tightening now refuses an unowned `ManifestId` from any transaction other than
    /// the one that minted it, regardless of whether abandon's removal landed, so re-using `mid` here
    /// would no longer distinguish the property under test. Content identity is irrelevant to the
    /// ref-level owner-slot check this proves, so a fresh manifest is just as conclusive a probe.
    (void)abandoned_build_id;
    auto rebuild = startBuildFor(s, ns, "part_1");
    const ManifestId rebuild_mid = rebuild->stageManifest({blobManifestEntry("data.bin", "kept")});
    EXPECT_NO_THROW(rebuild->precommitAdd(ns, "part_1", rebuild_mid));
}

/// BUG 2 regression for the never-precommitted path: a manifest that was STAGED but never precommitted is
/// still best-effort writer-deleted by abandon (pre-precommit debris) — only a LIVE precommit body is
/// spared. Confirms the fix narrows the skip to the precommitted manifest exactly.
TEST(CASPartWriteTxn, AbandonStillDeletesNeverPrecommittedStagedDebris)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");

    /// Two staged manifests: one becomes the precommit, the other is pure pre-precommit debris.
    const ManifestId debris = build->stageManifest({blobManifestEntry("debris.bin", "kept")});
    const ManifestId precommitted = build->stageManifest({blobManifestEntry("data.bin", "kept")});
    build->precommitAdd(ns, "part_1", precommitted);
    build->putBlob(idOf("kept"), BlobSource::fromString("kept"));

    build->abandon();

    /// The never-precommitted debris is best-effort deleted; the live precommit body survives.
    OperationForTest op(*b);
    EXPECT_FALSE((*op).head(s->layout().manifestKey(debris), Retry::once()).has_value())
        << "never-precommitted staged debris must still be best-effort deleted by abandon";
    EXPECT_TRUE((*op).head(s->layout().manifestKey(precommitted), Retry::once()).has_value())
        << "the live precommit body must be spared";
}

/// Task 6 (review finding 2): `abandon()`'s three audit `EventEmitter{*store}.emit(...)` calls are each
/// wrapped `try { ... } catch (...) { tryLogCurrentException(...); }`, mirroring `promote`'s own
/// post-durable emit guard -- a throwing sink (e.g. a bad_alloc growing the system-log queue, or a
/// Context/log-shutdown edge) must never turn an otherwise-successful abandon into a reported failure.
TEST(CASPartWriteTxn, AbandonSwallowsThrowingEventSink)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl_abandon_sink"};
    auto build = startBuildFor(s, ns, "part_1");

    const ManifestId mid = build->stageManifest({blobManifestEntry("data.bin", "kept")});
    build->precommitAdd(ns, "part_1", mid);
    build->putBlob(idOf("kept"), BlobSource::fromString("kept"));

    /// UNKNOWN_EXCEPTION (not LOGICAL_ERROR): mirrors `PromoteSwallowsPostDurableEventSinkFailure`
    /// above -- this simulates an arbitrary observer/sink callback failing, not a CAS invariant
    /// violation. LOGICAL_ERROR would abort the whole process under debug/sanitizer builds instead of
    /// behaving like a catchable exception.
    s->setEventSink([](const CasEvent &)
    {
        throw DB::Exception(DB::ErrorCodes::UNKNOWN_EXCEPTION, "injected event sink failure");
    });

    EXPECT_NO_THROW(build->abandon());
    s->setEventSink(nullptr);

    /// The precommit binding is gone despite the sink failure -- proven black-box exactly like
    /// `AbandonAppendsPrecommitRemovalAndKeepsLivePrecommitBody` above: a FRESH precommitAdd for the
    /// ref must succeed (it would instead throw CORRUPTED_DATA "add precommit ... already exists" had
    /// the throwing sink aborted the removal). The probe manifest is freshly staged BY `rebuild`
    /// itself, not `mid` (staged by `build`, a different transaction) -- A3 mint-tightening now refuses
    /// a foreign id unconditionally, so re-using `mid` would no longer isolate the property under test.
    auto rebuild = startBuildFor(s, ns, "part_1");
    const ManifestId rebuild_mid = rebuild->stageManifest({blobManifestEntry("data.bin", "kept")});
    EXPECT_NO_THROW(rebuild->precommitAdd(ns, "part_1", rebuild_mid));
}

namespace
{

/// Forces the SINGLE ref-log ('_log/' key) PUT that `abandon()`'s precommit-removal `appendRefOps`
/// issues to observe a PROVEN conflict instead of a genuine ambiguity. Mirrors
/// `RefWriterTestBackend::corrupt_key_substr` (gtest_cas_ref_writer.cpp, reproduced locally because
/// that class lives in a different translation unit): landing a DIFFERENT object at the intended key
/// makes `putIfAbsentControlled`'s resolve-before-reissue observe a real conflict and throw
/// CORRUPTED_DATA -- a CONCLUSIVE rejection ("do NOT wedge: the cache is unchanged and nothing of ours
/// is durable", CasRefLedger.cpp's `commitRefChunk`), unlike a genuinely-ambiguous timeout, which would
/// instead WEDGE the whole table's append lane (`rt->append_attempt`) until the SAME key resolves durable -- a
/// state a one-shot fault can never itself clear, since wedge resolution only re-GETs the intended key
/// and never re-PUTs it (proven by
/// `CASRefWriterAppendLane.WedgedLaneBlocksSameTableWhileOtherTableProceeds`). A conflict leaves the cached
/// ref-table state untouched, so the SAME logical retry reaches its append again -- and under INV-1 that
/// retry re-derives the SAME id from that unchanged state, so it meets the same occupant rather than
/// carving a fresh id around it.
class RefLogConflictOnceBackend final : public InMemoryBackend
{
public:
    String corrupt_key_substr;
    int corrupt_count = 0;

    /// The fault sits on the write primitive, which every conditional write reaches the store through.
    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value,
                                             TransportAccess & access) override
    {
        if (corrupt_count > 0 && !corrupt_key_substr.empty() && key.find(corrupt_key_substr) != String::npos)
        {
            --corrupt_count;
            /// The qualified call bypasses virtual dispatch entirely, so the foreign write does not
            /// re-enter this very override.
            (void)InMemoryBackend::write(key, bytes + String("\x01_FOREIGN_DIFFERENT"), expected_value, access);
            throw Poco::TimeoutException("RefLogConflictOnceBackend: a foreign different object landed; response lost");
        }
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }
};

}

/// Task 6 (review finding 2): `alive` now flips to false only AFTER the correctness-bearing precommit
/// removal's `appendRefOps` succeeds, so a caller that catches an append failure can retry `abandon()`
/// on the SAME object. Before the fix, `alive = false` ran unconditionally before that append, so a
/// retry would hit `requireAlive`'s "has been abandoned" LOGICAL_ERROR instead.
TEST(CASPartWriteTxn, AbandonRetryableAfterAppendFailure)
{
    auto b = std::make_shared<RefLogConflictOnceBackend>();
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const RootNamespace ns{"srv1/tbl_abandon_retry"};
    /// Stage B (Task 4-C): pin `ns`'s real incarnation to the Stage-A sentinel BEFORE the first real
    /// append, so the corruption injected below (at a key computed from that sentinel) actually lands
    /// on the path production writes to -- otherwise `precommitAdd` mints an unrelated random
    /// incarnation and the corruption below misses it entirely.
    DB::Cas::tests::casAdmitRecoverableEntry(*b, s->layout(), ns, s->liveWriterEpoch());
    auto build = startBuildFor(s, ns, "part_1");

    const ManifestId mid = build->stageManifest({blobManifestEntry("data.bin", "kept")});
    build->precommitAdd(ns, "part_1", mid);
    build->putBlob(idOf("kept"), BlobSource::fromString("kept"));

    b->corrupt_key_substr = s->layout().namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    b->corrupt_count = 1;

    /// First abandon(): the precommit-removal appendRefOps' single PUT observes a foreign object at its
    /// exact key (a proven conflict) -> CORRUPTED_DATA propagates.
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { build->abandon(); });

    /// The proven conflict fences the mount closed and schedules a remount (the append site routes
    /// through the anomaly policy exactly as the wedge-resolve site does). Re-arming only the test
    /// fence does not replace this runtime, so its immutable admitted generation remains stale and its
    /// terminal `Faulted` lane remains blocked behind that outer refusal.
    DB::Cas::tests::rearmMountFenceAfterAnomalyForTest(s);

    /// The retryability under test: the SAME object accepts a second abandon() -- `alive` was not
    /// flipped by the failed append, so this is not the "has been abandoned" condition the unfixed code
    /// produced. It reaches immutable-runtime admission and is refused by the stale generation; only a
    /// real remount may replace that runtime and reach a fresh lane.
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { build->abandon(); });

    /// The removal never landed, and nothing was written around the occupant: the precommit binding this
    /// build owns is still live, exactly where the failed abandon left it. That is the honest end state
    /// under the fail-closed contract -- the old proof (a fresh `precommitAdd` for the same ref
    /// succeeding, which showed the binding gone) needed one more successful append on a table that can
    /// no longer take one.
    String greatest_key;
    size_t foreign_objects = 0;
    OperationForTest op(*b);
    for (String cursor;;)
    {
        const ListPage page = (*op).list(b->corrupt_key_substr, cursor, 1000, Retry::once());
        for (const auto & listed : page.keys)
        {
            if (listed.key > greatest_key)
                greatest_key = listed.key;
            const auto body = (*op).read(listed.key, Retry::once());
            if (body && body->bytes.find("_FOREIGN_DIFFERENT") != String::npos)
                ++foreign_objects;
        }
        if (page.next_cursor.empty())
            break;
        cursor = page.next_cursor;
    }
    EXPECT_EQ(foreign_objects, 1u) << "the foreign object must still own the key it took";
    ASSERT_FALSE(greatest_key.empty());
    const auto greatest_body = (*op).read(greatest_key, Retry::once());
    ASSERT_TRUE(greatest_body.has_value());
    EXPECT_NE(greatest_body->bytes.find("_FOREIGN_DIFFERENT"), String::npos)
        << "the foreign occupant must still be the highest id in this table's stream: a log object above "
           "it would mean an append carved a fresh id around the damage instead of failing closed";
}

/// ------------------------------------------------------------------------------------------------
/// OQ7 manifest-cap fail-close (S07): the scenario suite tried to reach `stageManifest`'s encoded-bytes
/// cap through a wide-column SQL `INSERT`, but the cap sits 3+ orders of magnitude above what dev SQL
/// can reach in reasonable time (confirmed: even a 20000-column full-scale insert cannot get there). So
/// this P0 safety path is not scenario-testable and is exercised directly here instead.
/// ------------------------------------------------------------------------------------------------

namespace
{

uint64_t manifestObjectCap()
{
    return traitsFor(FormatId::PartManifest).object_cap;
}

PartManifest manifestWithEncodedSize(const RootNamespace & ns, const ManifestRef & ref, size_t encoded_size)
{
    PartManifest manifest;
    manifest.root_namespace_id = ns;
    manifest.ref = ref;
    const size_t empty_size = encodePartManifest(manifest).size();

    ManifestEntry entry;
    entry.path = "0/";
    entry.placement = EntryPlacement::Blob;
    entry.ref = BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(UInt128{0x42})};
    entry.blob_size = 12345;
    manifest.entries = {entry};
    const size_t entry_overhead = encodePartManifest(manifest).size() - empty_size - entry.path.size();
    const size_t entry_count = 2 * manifestObjectCap() / traitsFor(FormatId::PartManifest).line_cap;
    const size_t framing_size = empty_size + std::to_string(entry_count).size() - 1;
    const size_t path_bytes = encoded_size - framing_size - entry_count * entry_overhead;

    manifest.entries.clear();
    manifest.entries.reserve(entry_count);
    for (size_t i = 0; i < entry_count; ++i)
    {
        entry.path = std::to_string(i) + "/";
        entry.path.resize(path_bytes / entry_count + (i < path_bytes % entry_count), 'a');
        manifest.entries.push_back(entry);
    }
    return manifest;
}

}

/// Boundary case 1/2: a manifest whose encoded size is exactly the cap stages successfully. Many entries
/// reach that size so that every record line stays under the line cap and the body decodes.
TEST(CASPartWriteTxn, ManifestCapEncodedBytesJustUnderStagesSuccessfully)
{
    auto b = std::make_shared<InMemoryBackend>();
    /// A frozen boot_ms_fn (not the shared openPool helper): this test's manifest sits just under the
    /// 256 MiB cap, so encodePartManifest/sealObject do real, sizeable CPU work before the single
    /// InMemoryBackend put (which always succeeds deterministically, no faults). Under heavy
    /// instrumentation (TSan) that encode+seal step alone can take long enough in real wall-clock time
    /// to cross the mount lease's fence margin (CasMountRuntime::refAppendFenceOk) and the CAS request
    /// controller's own deadline (both consult the SAME injected clock, CasRefLedger.cpp) before the
    /// attempt even resolves -- a sanitizer-speed artifact unrelated to what this test verifies. Freezing
    /// the clock decouples the outcome from real execution speed: the single attempt now succeeds or
    /// fails purely on the backend's own (deterministic) behavior, on any build.
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .boot_ms_fn = [] { return uint64_t{0}; }});
    const RootNamespace ns{"srv1/tbl"};

    auto build = startBuildFor(s, ns, "wide_part");
    PartManifest manifest = manifestWithEncodedSize(
        ns, ManifestRef{s->liveWriterEpoch(), build->buildSeq(), 1}, manifestObjectCap());
    ASSERT_EQ(encodePartManifest(manifest).size(), manifestObjectCap());
    const ManifestId id = build->stageManifest(std::move(manifest.entries));
    EXPECT_EQ(id.root_namespace, ns);
    OperationForTest op(*b);
    EXPECT_TRUE((*op).head(s->layout().manifestKey(id), Retry::once()).has_value())
        << "a just-under-cap manifest must actually be written";
}

/// Boundary case 2/2: a manifest whose encoded size exceeds the cap by one byte throws `LIMIT_EXCEEDED`
/// fail-closed, BEFORE the body write — no manifest object lands in the backend for the rejected attempt.
TEST(CASPartWriteTxn, ManifestCapEncodedBytesOverThrowsBeforeBodyWrite)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};

    auto build = startBuildFor(s, ns, "wide_part");
    PartManifest manifest = manifestWithEncodedSize(
        ns, ManifestRef{s->liveWriterEpoch(), build->buildSeq(), 1}, manifestObjectCap() + 1);
    ASSERT_EQ(encodePartManifest(manifest).size(), manifestObjectCap() + 1);

    OperationForTest op(*b);
    const size_t keys_before = (*op).list("", "", 100, Retry::once()).keys.size();
    bool threw = false;
    try
    {
        build->stageManifest(std::move(manifest.entries));
    }
    catch (const DB::Exception & e)
    {
        threw = true;
        EXPECT_EQ(e.code(), DB::ErrorCodes::LIMIT_EXCEEDED);
        EXPECT_NE(e.message().find("exceeds cap"), String::npos) << e.message();
    }
    EXPECT_TRUE(threw) << "an over-cap manifest must throw, not silently truncate or accept";

    /// Fail-closed BEFORE the body write: the over-cap attempt must not have created ANY new object
    /// (no partial state, no orphaned blob/manifest debris for a manifest that was never accepted).
    const size_t keys_after = (*op).list("", "", 100, Retry::once()).keys.size();
    EXPECT_EQ(keys_before, keys_after)
        << "stageManifest must fail closed before writing the manifest body, leaving no new objects";
}

/// A `..` path segment is refused before any object exists.
#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(CASPartWriteTxn, StageManifestRefusesAnEntryPathWithDotDot)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");

    OperationForTest op(*b);
    const size_t keys_before = (*op).list("", "", 100, Retry::once()).keys.size();
    expectThrowsCodeWithMessage(DB::ErrorCodes::LOGICAL_ERROR, "invalid entry path", [&]
    {
        build->stageManifest({blobManifestEntry("a/../b.bin", "x")});
    });
    EXPECT_EQ((*op).list("", "", 100, Retry::once()).keys.size(), keys_before);
}
#else
TEST(CASPartWriteTxnDeathTest, StageManifestRefusesAnEntryPathWithDotDot)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};
    auto build = startBuildFor(s, ns, "part_1");

    CAS_EXPECT_DEATH(
        {
            build->stageManifest({blobManifestEntry("a/../b.bin", "x")});
            std::_Exit(0);
        },
        "invalid entry path");
}
#endif

TEST(CASPartWriteTxn, StageManifestRejectsOversizedEntryRecordBeforeBodyWrite)
{
    for (const char path_char : {'a', '"', '\x01'})
    {
        SCOPED_TRACE(static_cast<int>(path_char));
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = openPool(backend);
        const RootNamespace ns{"srv1/oversized-entry-record"};
        auto build = startBuildFor(store, ns, "part");

        ManifestEntry entry;
        /// The path alone escapes to at least `line_cap` bytes, so the record line is over the cap.
        const size_t escaped_char_bytes = path_char == 'a' ? 1 : path_char == '"' ? 2 : 6;
        const size_t line_cap = traitsFor(FormatId::PartManifest).line_cap;
        entry.path = String((line_cap + escaped_char_bytes - 1) / escaped_char_bytes, path_char);
        entry.placement = EntryPlacement::Inline;
        entry.inline_bytes = "payload";
        expectThrowsCode(DB::ErrorCodes::LIMIT_EXCEEDED, [&] { build->stageManifest({entry}); });

        OperationForTest op(*backend);
        EXPECT_TRUE((*op).list(store->layout().manifestNamespacePrefix(ns), "", 10, Retry::once()).keys.empty());
        EXPECT_FALSE(store->resolveRef(ns, "part"));
    }
}

TEST(CASPartWriteTxn, PromoteSendsNoManifestGet)
{
    auto b = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/tbl"};

    auto build = startBuildFor(s, ns, "part_1");
    const ManifestId id = build->stageManifest({blobManifestEntry("data.bin", "payload")});
    build->precommitAdd(ns, "part_1", id);
    build->putBlob(idOf("payload"), BlobSource::fromString("payload"));
    const uint64_t lists_before_promote = b->listTotal();
    EXPECT_TRUE(build->promote(ns, "part_1", build->buildId(), id));
    EXPECT_EQ(b->listTotal(), lists_before_promote);

    const String key = s->layout().manifestKey(id);
    EXPECT_EQ(b->getCount(key), 0u);
    EXPECT_EQ(b->getStreamCount(key), 0u);
    EXPECT_EQ(b->headCount(key), 0u);
    EXPECT_EQ(b->writeCount(key), 1u) << "the counters must observe the manifest key at all";
    /// After the counts: a reader may read the body.
    EXPECT_TRUE(s->resolveRef(ns, "part_1").has_value());
}

namespace
{

/// `owner` staged and precommitted `id` for ref `part_1`; `other`, a build for the same ref, did not stage it.
/// The body has no `Blob` entry, so the dependency-proof check has no leaf to refuse.
struct ForeignStagedManifest
{
    std::shared_ptr<InMemoryBackend> backend = std::make_shared<InMemoryBackend>();
    PoolPtr store = openPool(backend);
    RootNamespace ns{"srv1/tbl"};
    PartWriteTxnPtr owner = startBuildFor(store, ns, "part_1");
    ManifestId id = owner->stageManifest({});
    PartWriteTxnPtr other;

    explicit ForeignStagedManifest(bool abandon_owner)
    {
        owner->precommitAdd(ns, "part_1", id);
        if (abandon_owner)
            owner->abandon();
        other = startBuildFor(store, ns, "part_1");
    }
};

}

/// Only the staged-id check stands between a foreign id and a commit.
#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(CASPartWriteTxn, PromoteOfAManifestStagedElsewhereIsRefused)
{
    ForeignStagedManifest f(/*abandon_owner=*/false);

    const size_t tail = f.store->tailSinceSnapshotCountForTest(f.ns);
    try
    {
        f.other->promote(f.ns, "part_1", f.other->buildId(), f.id);
        FAIL() << "promote must refuse a manifest this transaction did not stage";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::LOGICAL_ERROR);
        EXPECT_NE(e.message().find("was not staged by this transaction"), String::npos) << e.message();
        EXPECT_NE(e.message().find(u128ToHex(f.other->buildId())), String::npos) << e.message();
        EXPECT_NE(e.message().find("'part_1' in namespace '" + f.ns.string() + "'"), String::npos) << e.message();
    }
    EXPECT_EQ(f.store->tailSinceSnapshotCountForTest(f.ns), tail);
    EXPECT_FALSE(f.store->resolveRef(f.ns, "part_1").has_value());

    EXPECT_TRUE(f.owner->promote(f.ns, "part_1", f.owner->buildId(), f.id)) << "the transaction that staged it still promotes";
}
#endif

#if defined(DEBUG_OR_SANITIZER_BUILD)
TEST(CASPartWriteTxnDeathTest, PromoteOfAManifestStagedElsewhereAborts)
{
    ForeignStagedManifest f(/*abandon_owner=*/false);

    CAS_EXPECT_DEATH(
        {
            f.other->promote(f.ns, "part_1", f.other->buildId(), f.id);
            std::_Exit(0);
        },
        "was not staged by this transaction");
}
#endif

/// The staged-id check precedes the live-precommit check: a foreign id whose precommit was abandoned gets the
/// staged-id refusal, not the retry-later refusal of a lost owner.
#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(CASPartWriteTxn, PromoteOfAnAbandonedForeignManifestIsRefusedAsNotStaged)
{
    ForeignStagedManifest f(/*abandon_owner=*/true);

    const size_t tail = f.store->tailSinceSnapshotCountForTest(f.ns);
    try
    {
        f.other->promote(f.ns, "part_1", f.other->buildId(), f.id);
        FAIL() << "promote must refuse a manifest this transaction did not stage";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::LOGICAL_ERROR) << e.message();
        EXPECT_NE(e.message().find("was not staged by this transaction"), String::npos) << e.message();
    }
    EXPECT_EQ(f.store->tailSinceSnapshotCountForTest(f.ns), tail);
    EXPECT_FALSE(f.store->resolveRef(f.ns, "part_1").has_value());
}
#endif

#if defined(DEBUG_OR_SANITIZER_BUILD)
TEST(CASPartWriteTxnDeathTest, PromoteOfAnAbandonedForeignManifestAbortsAsNotStaged)
{
    ForeignStagedManifest f(/*abandon_owner=*/true);

    CAS_EXPECT_DEATH(
        {
            f.other->promote(f.ns, "part_1", f.other->buildId(), f.id);
            std::_Exit(0);
        },
        "was not staged by this transaction");
}
#endif

/// spec §9.9 (mixed-algo pools, Phase 3 T2) — the W-DEP-SET cross-satisfaction crux: a manifest with
/// two entries carrying the SAME digest VALUE under TWO DIFFERENT algos (`ch128:X` / `xxh3:X`). Only
/// `ch128:X`'s body is ever putBlob'd; `xxh3:X`'s body never lands anywhere. Promote MUST fail closed —
/// the materialized `ch128:X` proof must never satisfy the missing `xxh3:X` proof.
/// This test is RED (wrongly passes / silently promotes) if `PartWriteTxn::deps` (the W-DEP-SET) were keyed on
/// a bare digest instead of the full `BlobRef` pair: both entries would collapse to the SAME map key
/// (the digest alone), so the proof query would report the xxh3 leaf as edge-protected via the ch128
/// entry's putBlob and promote would skip its revalidation (and hence its absence) entirely.
TEST(CASPartWriteTxn, WDepSetCrossAlgoSatisfactionFailsClosed)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv/tbl"};

    const String payload = "shared-digest-value";
    const BlobDigest shared_digest = BlobDigest::fromU128(u128Of(payload));

    ManifestEntry e_ch128;
    e_ch128.path = "a.bin";
    e_ch128.placement = EntryPlacement::Blob;
    e_ch128.ref = BlobRef{BlobHashAlgo::CityHash128, shared_digest};
    e_ch128.blob_size = payload.size();

    ManifestEntry e_xxh3;
    e_xxh3.path = "b.bin";
    e_xxh3.placement = EntryPlacement::Blob;
    e_xxh3.ref = BlobRef{BlobHashAlgo::XXH3_128, shared_digest};   /// SAME digest bytes, DIFFERENT algo
    e_xxh3.blob_size = payload.size();

    auto build = startBuildFor(s, ns, "part_mixed");
    const ManifestId id = build->stageManifest({e_ch128, e_xxh3});
    build->precommitAdd(ns, "part_mixed", id);

    /// Only the ch128 leaf's body is ever uploaded — its BlobId hex is the digest at the ch128 width,
    /// which addresses EXACTLY `e_ch128`'s object key (`blobs/ch128/...`), a DISTINCT key from
    /// `e_xxh3`'s (`blobs/xxh3/...`), even though the raw digest bytes are identical.
    build->putBlob(BlobRef{BlobHashAlgo::CityHash128, shared_digest}, BlobSource::fromString(payload));

    /// Promotion must fail closed: the xxh3:X leaf has no dependency proof — never silently
    /// satisfied by the ch128:X entry's materialized proof (same digest bytes, distinct object key). §4
    /// manifest-trust catches an unsatisfied leaf by the dependency set and
    /// fails closed with LOGICAL_ERROR — a staging bug — without any backend probe on the xxh3 key.
    CAS_EXPECT_DEATH(
        {
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            build->promote(ns, "part_mixed", build->buildId(), id);
        },
        "no dependency proof");

    /// No committed ref appears — the promote aborted before installing one.
    EXPECT_FALSE(s->resolveRef(ns, "part_mixed").has_value());
}

/// =====================================================================================
/// Task B (chaos-tolerance-report §Task B): stageManifest's part-manifest conditional PUT rides
/// budgeted attempts with resolve-before-reissue, instead of the old single bare attempt (which a
/// 19s object-store pause killed while every read path survived).
/// =====================================================================================

namespace
{

/// Faults the part-manifest body PUT (`/cas/manifests/` keys) with an ambiguous
/// (Unresolved-classified) timeout a bounded number of times, mirroring RefWriterTestBackend's fault
/// seam (gtest_cas_ref_writer.cpp). Part manifests use the small-object `putIfAbsent` primitive.
class ManifestPutFaultBackend final : public InMemoryBackend
{
public:
    int fault_count = 0;                 /// remaining ambiguous faults on matching body PUTs
    bool land_despite_fault = false;     /// the faulted attempt's own write actually lands (response lost)
    String plant_different_on_fault;     /// a FOREIGN different body lands at the key before the fault
    int put_attempts = 0;                /// matching body-PUT attempts observed
    /// Past this many attempts the double stops faulting and raises a deterministic local failure
    /// instead, which every loop here surfaces unchanged. A caller whose retries are no longer bounded
    /// therefore FAILS on the wrong error code rather than running until the suite times out. 0 = off.
    int attempt_cap = 0;
    int refuse_count = 0;                /// remaining definite refusals of matching body PUTs

    /// The fault sits on the write primitive: a staged part-manifest body is a create, which is a
    /// `write` with no precondition.
    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value,
                                             TransportAccess & access) override
    {
        if (!isManifestBodyKey(key))
            return InMemoryBackend::write(key, bytes, expected_value, access);
        ++put_attempts;
        if (attempt_cap > 0 && put_attempts > attempt_cap)
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS,
                "ManifestPutFaultBackend: {} attempts exceeded the cap of {}; the caller's retries are "
                "no longer bounded", put_attempts, attempt_cap);
#if USE_AWS_S3
        if (refuse_count > 0)
        {
            --refuse_count;
            throw DB::S3Exception("ManifestPutFaultBackend: simulated malformed request",
                                  Aws::S3::S3Errors::UNKNOWN, "MalformedXML");
        }
#endif
        maybeFault(key, bytes, access);
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }

private:
    static bool isManifestBodyKey(const String & key) { return key.find("/cas/manifests/") != String::npos; }

    /// One fault: apply the configured server-side effect, then lose the response.
    void maybeFault(const String & key, const String & bytes, TransportAccess & access)
    {
        if (fault_count <= 0)
            return;
        --fault_count;
        if (!plant_different_on_fault.empty())
            (void)InMemoryBackend::write(key, plant_different_on_fault, std::nullopt, access);
        else if (land_despite_fault)
            (void)InMemoryBackend::write(key, bytes, std::nullopt, access);
        throw Poco::TimeoutException("ManifestPutFaultBackend: simulated ambiguous result (response lost)");
    }
};

}

/// The core ride: two consecutive ambiguous timeouts on the part-manifest body PUT (each resolved
/// to "absent" by the engine's exact read), then a clean third attempt. The old single-attempt
/// path fails the whole stage on the FIRST timeout (the observed 19s-pause INSERT kill); the
/// engine's write loop must ride its policy and succeed.
TEST(CASPartWriteTxnStageManifestRetry, AmbiguousTimeoutsThenCommitSucceedsWithinBudget)
{
    auto b = std::make_shared<ManifestPutFaultBackend>();
    auto s = openPool(b);
    useVirtualMountRequestClock(s);
    const RootNamespace ns{"srv/tbl"};

    auto build = startBuildFor(s, ns, "part_retry");
    b->fault_count = 2;
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", "a")});

    EXPECT_EQ(b->put_attempts, 3) << "two faulted attempts + the committing third";
    OperationForTest op(*b);
    const auto got = (*op).read(s->layout().manifestKey(id), Retry::once());
    ASSERT_TRUE(got.has_value()) << "the staged manifest body must be durable";
    EXPECT_EQ(decodePartManifest(openObject(FormatId::PartManifest, got->bytes)).ref, id.ref);
}

/// Ambiguous-but-landed: the FIRST attempt's response is lost AFTER the write actually landed
/// server-side. Resolve-before-reissue's exact-GET observes the identical bytes and reports
/// Committed — the stage succeeds WITHOUT a reissue (no duplicate PUT of the object), and the
/// `ManifestPut` audit event carries the landed incarnation's token (from the resolve GET).
TEST(CASPartWriteTxnStageManifestRetry, AmbiguousLandedWriteResolvesToCommittedWithoutReissue)
{
    auto b = std::make_shared<ManifestPutFaultBackend>();
    /// Heap-owned, not a plain local: `~Pool` emits terminate events into the sink, and a background
    /// publish can hold an extra `shared_from_this()` past this frame's return regardless of
    /// declaration order relative to the Pool, so a by-reference capture of a local would dangle.
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = openPool(b);
    const RootNamespace ns{"srv/tbl"};

    s->setEventSink([events](const CasEvent & e)
    {
        events->push(e);
    });

    auto build = startBuildFor(s, ns, "part_landed");
    b->fault_count = 1;
    b->land_despite_fault = true;
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", "a")});

    EXPECT_EQ(b->put_attempts, 1) << "a landed ambiguous attempt must be resolved, never reissued";
    const String key = s->layout().manifestKey(id);
    {
        OperationForTest op(*b);
        ASSERT_TRUE((*op).read(key, Retry::once()).has_value());
    }

    const std::vector<CasEvent> observed_events = events->snapshot();
    const auto ev = std::find_if(observed_events.begin(), observed_events.end(),
                                 [](const CasEvent & e) { return e.event_type == CasLogEventType::ManifestWrite; });
    ASSERT_NE(ev, observed_events.end()) << "the stage must still emit its ManifestPut audit event";
    CasRequests probe(b, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    CasOperation probe_op = probe.admit();
    const auto landed = probe_op.head(key, Retry::standard());
    ASSERT_TRUE(landed.has_value());
    EXPECT_EQ(ev->object_version, landed->etag.render())
        << "the audit token must be the landed incarnation, rendered";
}

/// A DIFFERENT object at the exact staged key (a foreign body ahead of our ambiguous attempt) is a
/// proven conflict — the NoManifestIdReuse invariant broke — and must stay the loud CORRUPTED_DATA
/// class: never a retry signal, never silently adopted.
TEST(CASPartWriteTxnStageManifestRetry, DifferentObjectAtKeyStaysLoudConflict)
{
    auto b = std::make_shared<ManifestPutFaultBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv/tbl"};

    auto build = startBuildFor(s, ns, "part_conflict");
    b->fault_count = 1;
    b->plant_different_on_fault = "a-foreign-different-manifest-body";
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        build->stageManifest({blobManifestEntry("a.bin", "a")});
    });
    EXPECT_EQ(b->put_attempts, 1) << "a proven conflict is never retried";
}

/// Policy exhaustion: EVERY attempt is ambiguous and nothing ever lands. The write gives up, and
/// stageManifest maps that to NETWORK_ERROR — the same retryable abort class the ref-log lane's
/// exhausted budget maps to. Nothing was durably named: the caller re-stages with a fresh ManifestId.
///
/// Two things make the BOUND itself observable rather than assumed. The injected clock is advanced by
/// each reissue's own sleep, so the policy's window closes after a handful of attempts instead of after
/// a real request window; and the double refuses deterministically past a cap far above that handful, so
/// a stage whose retries stopped being bounded fails on the wrong error code instead of running until
/// the suite times out. The exact attempt COUNT belongs to the request policy and is pinned where that
/// policy lives.
TEST(CASPartWriteTxnStageManifestRetry, BudgetExhaustionMapsToNetworkError)
{
    auto b = std::make_shared<ManifestPutFaultBackend>();
    auto s = openPool(b);
    const VirtualRequestClock clock = useVirtualMountRequestClock(s, /*step_ms=*/10'000);
    const RootNamespace ns{"srv/tbl"};

    auto build = startBuildFor(s, ns, "part_exhausted");
    b->fault_count = 1000000;
    b->attempt_cap = 100;
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&]
    {
        build->stageManifest({blobManifestEntry("a.bin", "a")});
    });
    EXPECT_GT(b->put_attempts, 1) << "the ambiguous attempt must be reissued before the write gives up";
    EXPECT_LE(b->put_attempts, b->attempt_cap) << "the policy's window, not the double's cap, ended it";
    EXPECT_GT(clock.sleeps->load(), 0u)
        << "the reissues were paced on the injected clock, so this exhaustion cost no wall time";
    /// Over the namespace's whole manifest prefix rather than one computed key: the ordinal the build
    /// would have used is arithmetic this assertion should not have to reproduce to stay true.
    OperationForTest op(*b);
    EXPECT_TRUE((*op).list(s->layout().manifestNamespacePrefix(ns), "", 10, Retry::once()).keys.empty())
        << "an exhausted stage names nothing durable";
}

#if USE_AWS_S3
/// A definitely refused body PUT throws from `stageManifest`, so no id exists that a `promote` could name.
TEST(CASPartWriteTxnStageManifestRetry, RefusedPutReturnsNoId)
{
    auto b = std::make_shared<ManifestPutFaultBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv/tbl"};

    auto build = startBuildFor(s, ns, "part_refused");
    b->refuse_count = 1;
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "definitively failed", [&]
    {
        build->stageManifest({blobManifestEntry("a.bin", "a")});
    });
    EXPECT_EQ(b->put_attempts, 1);
    OperationForTest op(*b);
    EXPECT_TRUE((*op).list(s->layout().manifestNamespacePrefix(ns), "", 10, Retry::once()).keys.empty());
}
#endif

/// =====================================================================================
/// Blob publication retries re-stream from the writer's replayable source. A retry after a failed
/// server-side copy retags and streams from the intact source instead of repeating the copy.
/// =====================================================================================

namespace
{

/// Faults unconditional blob publications with an ambiguous timeout a bounded number of times.
/// Blob metadata writes (`.meta` keys, plain `putIfAbsent`) are never faulted.
class BlobPutFaultBackend final : public InMemoryBackend
{
public:
    /// Unhide the legacy overload the primitive override below would otherwise hide.
    using InMemoryBackend::head;
    int fault_count = 0;                 /// remaining ambiguous faults on matching create attempts
    bool land_despite_fault = false;     /// the faulted attempt's own write actually lands (response lost)
    bool fault_is_not_std_exception = false;  /// the injected fault does not derive from `std::exception`
    std::exception_ptr fault;            /// thrown instead of the ambiguous timeout when set
    int publish_stream_attempts = 0;     /// unconditional streaming publications observed
    int publish_copy_attempts = 0;       /// unconditional native-copy publications observed
    int blob_head_attempts = 0;          /// transaction-level blob observations
    /// Blob-body `HEAD`s answered normally before the faults start, and how many then time out; negative: all of them.
    int head_fault_skip = 0;
    int head_fault_count = 0;
    std::exception_ptr head_fault;       /// thrown instead of the timeout when set
    std::function<void()> on_head_fault; /// runs before each faulted HEAD is thrown
    std::function<void()> on_publish;    /// runs before each publication, for a test that spends time in one
    /// The envelope of every streaming publication the store was asked to make, in order. A test reads
    /// it to prove two physical publications were two DIFFERENT bodies.
    std::vector<String> published_envelopes;

    /// Both seams sit on the transport primitives: the writer's mandatory HEAD and its publication
    /// both reach the store through them.
    std::optional<RawMeta> head(const String & key, TransportAccess & access) override
    {
        if (isBlobBodyKey(key))
        {
            ++blob_head_attempts;
            if (head_fault_skip > 0)
                --head_fault_skip;
            else if (head_fault_count != 0)
            {
                if (head_fault_count > 0)
                    --head_fault_count;
                if (on_head_fault)
                    on_head_fault();
                if (head_fault)
                    std::rethrow_exception(head_fault);
                throw Poco::TimeoutException("BlobPutFaultBackend: simulated HEAD timeout");
            }
        }
        return InMemoryBackend::head(key, access);
    }

    void publish(const BlobPublishRequest & request, TransportAccess & access) override
    {
        if (const auto * streaming = std::get_if<StreamingBlobPublication>(&request.publication))
        {
            ++publish_stream_attempts;
            published_envelopes.push_back(streaming->fresh_envelope);
        }
        else
            ++publish_copy_attempts;
        if (on_publish)
            on_publish();

        if (fault_count > 0)
        {
            --fault_count;
            if (land_despite_fault)
                InMemoryBackend::publish(request, access);
            else if (const auto * streaming = std::get_if<StreamingBlobPublication>(&request.publication))
                (void)streaming->open_payload();
            if (fault_is_not_std_exception)
                throw NotAStdException{};
            if (fault)
                std::rethrow_exception(fault);
            throw Poco::TimeoutException("BlobPutFaultBackend: simulated ambiguous publication (response lost)");
        }
        InMemoryBackend::publish(request, access);
    }

private:
    struct NotAStdException
    {
    };

    static bool isBlobBodyKey(const String & key)
    {
        return key.find("/blobs/") != String::npos && !key.ends_with(".meta");
    }

};

/// A store over a BlobPutFaultBackend. The publication loop's own bound is what these tests pin, so
/// nothing here configures a request policy: a faulted publication is one physical attempt, and the
/// loop's next iteration is what reissues it.
PoolPtr openBlobFaultPool(const std::shared_ptr<BlobPutFaultBackend> & b)
{
    PoolPtr store = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    /// The publication loop paces its iterations on the engine's clock, so drive that clock virtually:
    /// eight iterations of real jittered backoff would be seconds of wall time per test.
    useVirtualMountRequestClock(store);
    return store;
}

/// A replayable BlobSource that COUNTS its own re-streams — pins INV-1's "retry = fresh re-stream
/// from the writer's own source" (never a GET of the dying/failed object).
BlobSource countingSource(const String & payload, int & payload_streams)
{
    BlobSource source;
    source.size = payload.size();
    source.open = [payload, &payload_streams]() -> std::unique_ptr<DB::ReadBuffer>
    {
        ++payload_streams;
        return std::make_unique<DB::ReadBufferFromOwnString>(payload);
    };
    return source;
}

}

/// The core ride: two consecutive ambiguous timeouts on the blob-body streaming PUT (each resolved
/// "absent" by the controller's occupancy HEAD), then a clean third attempt. The old single-attempt
/// path failed the whole INSERT on the FIRST timeout (the raw Poco::TimeoutException escaped
/// putBlob); the controller path rides its budget, RE-STREAMING the payload from the writer's own
/// replayable source on every attempt.
TEST(CASPartWrite, AmbiguousTimeoutsThenCommitRestreamsFromSource)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-A";

    auto build = startBuildFor(s, ns, "part_blob_retry");
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
    build->precommitAdd(ns, "part_blob_retry", id);

    int payload_streams = 0;
    b->fault_count = 2;
    const PutBlobResult res = build->putBlob(idOf(payload), countingSource(payload, payload_streams));
    EXPECT_EQ(res.size, payload.size());

    EXPECT_EQ(b->publish_stream_attempts, 3) << "two ambiguous publications + the committing third";
    EXPECT_EQ(b->blob_head_attempts, 3) << "every outer retry restarts from a fresh blob HEAD";
    EXPECT_EQ(payload_streams, 3) << "every reissue must RE-STREAM from the writer's own source (INV-1)";
    OperationForTest op(*b);
    EXPECT_TRUE((*op).head(s->layout().blobKey(idOf(payload)), Retry::once()).has_value()) << "the blob body must be durable";
}

/// Ambiguous-but-landed: the first publication's response is lost after the body landed, so the
/// marker was never created. A present body without a marker is never adopted, so the landed attempt
/// costs one more publication, after which the marker is `Clean`.
TEST(CASPartWrite, AmbiguousLandedWriteIsAdoptedByTheNextAttempt)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    /// Heap-owned, not a plain local: `~Pool` emits terminate events into the sink, and a background
    /// publish can hold an extra `shared_from_this()` past this frame's return regardless of
    /// declaration order relative to the Pool, so a by-reference capture of a local would dangle.
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-B";

    s->setEventSink([events](const CasEvent & e)
    {
        events->push(e);
    });

    auto build = startBuildFor(s, ns, "part_blob_landed");
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
    build->precommitAdd(ns, "part_blob_landed", id);

    int payload_streams = 0;
    b->fault_count = 1;
    b->land_despite_fault = true;
    const PutBlobResult res = build->putBlob(idOf(payload), countingSource(payload, payload_streams));
    EXPECT_EQ(res.size, payload.size());

    EXPECT_EQ(b->publish_stream_attempts, 1) << "the landed body has no intent, so the next attempt adopts it";
    EXPECT_EQ(b->blob_head_attempts, 2);
    EXPECT_EQ(payload_streams, 1);

    const std::vector<CasEvent> observed_events = events->snapshot();
    EXPECT_EQ(std::count_if(observed_events.begin(), observed_events.end(),
                            [](const CasEvent & e) { return e.event_type == CasLogEventType::BlobReuse; }), 1);
    EXPECT_EQ(std::count_if(observed_events.begin(), observed_events.end(),
                            [](const CasEvent & e) { return e.event_type == CasLogEventType::BlobWrite; }), 0);
}

/// Every physical publication mints its own envelope, and the request engine never reissues one. Two
/// attempts sharing an `incarnation_tag` would send byte-identical bodies, so on a
/// content-derived-ETag dialect the republished body would read back as the incarnation GC condemned,
/// and GC's exact-incarnation delete would then remove a live body.
TEST(CASPartWrite, EveryPhysicalPublicationMintsAFreshIncarnationTag)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-fresh-tag";

    auto build = startBuildFor(s, ns, "part_blob_fresh_tag");
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
    build->precommitAdd(ns, "part_blob_fresh_tag", id);

    int payload_streams = 0;
    b->fault_count = 1;
    const PutBlobResult res = build->putBlob(idOf(payload), countingSource(payload, payload_streams));
    EXPECT_EQ(res.size, payload.size());

    ASSERT_EQ(b->published_envelopes.size(), 2u) << "one ambiguous publication and the committing second";
    EXPECT_NE(b->published_envelopes[0], b->published_envelopes[1])
        << "the second physical publication re-sent the first one's envelope";

    const uint64_t object_size = s->poolMeta().blob_header_len + payload.size();
    const auto first = decodeEnvelopeHeader(b->published_envelopes[0], object_size, ObjectKind::Blob);
    const auto second = decodeEnvelopeHeader(b->published_envelopes[1], object_size, ObjectKind::Blob);
    EXPECT_TRUE(first.incarnation_tag != second.incarnation_tag)
        << "a repeated incarnation_tag is a repeated incarnation: GC's condemn would name the live body";
}

/// Each request of the publication loop has a window of its own, so a publication that burns four ninths
/// of a window does not shorten the next request. The loop ends at the eight-publication cap and the
/// retry-later error it throws carries the last publication's message.
TEST(CASPartWrite, EnsureBlobPresentEndsAtTheEighthAmbiguousPublication)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    s->mountRequests().setNowFnForTest([now] { return now->load(); });
    s->mountRequests().setSleepFnForTest([now](uint64_t ms) { now->fetch_add(ms + 1); });
    b->on_publish = [now] { now->fetch_add(kDefaultRequestWindowMs * 4 / 9); };

    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-long-loop";
    auto build = startBuildFor(s, ns, "part_blob_long_loop");
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
    build->precommitAdd(ns, "part_blob_long_loop", id);

    int payload_streams = 0;
    b->fault_count = 8;
    String message;
    try
    {
        (void)build->putBlob(idOf(payload), countingSource(payload, payload_streams));
        ADD_FAILURE() << "the eighth ambiguous publication must end the loop";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
        message = e.message();
    }

    EXPECT_EQ(b->publish_stream_attempts, 8);
    EXPECT_NE(message.find("simulated ambiguous publication"), String::npos) << message;
    /// More than three request windows: no window spans the loop's requests.
    EXPECT_GT(now->load(), kDefaultRequestWindowMs * 3);
}

/// The eighth publication is the last one the loop may make: a body that lands on it is committed.
TEST(CASPartWrite, ABodyPublishedOnTheEighthAttemptCommits)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-eighth";
    auto build = startBuildFor(s, ns, "part_blob_eighth");
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
    build->precommitAdd(ns, "part_blob_eighth", id);

    int payload_streams = 0;
    b->fault_count = 7;
    const PutBlobResult res = build->putBlob(idOf(payload), countingSource(payload, payload_streams));

    EXPECT_EQ(res.size, payload.size());
    EXPECT_EQ(b->publish_stream_attempts, 8);
    EXPECT_NO_THROW(build->promote(ns, "part_blob_eighth", build->buildId(), id));
}

/// A fault that is not a `std::exception` ends the loop like any other ambiguous publication, and
/// the error still says what the last publication failed with.
TEST(CASPartWrite, ANonStdExceptionOnTheEighthPublicationKeepsItsMessage)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-non-std";
    auto build = startBuildFor(s, ns, "part_blob_non_std");
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
    build->precommitAdd(ns, "part_blob_non_std", id);

    int payload_streams = 0;
    b->fault_count = 8;
    b->fault_is_not_std_exception = true;
    String message;
    try
    {
        (void)build->putBlob(idOf(payload), countingSource(payload, payload_streams));
        ADD_FAILURE() << "the eighth ambiguous publication must end the loop";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
        message = e.message();
    }

    EXPECT_EQ(b->publish_stream_attempts, 8);
    EXPECT_NE(message.find("NotAStdException"), String::npos) << message;
}

namespace
{

/// Fires an injected side effect once, immediately after the watched key's body read returns -- the
/// point at which `ensureBlobPresent` has everything it needs and is about to render its verdict.
class RearmAfterMetaReadBackend final : public InMemoryBackend
{
public:
    String watched_key;
    std::function<void()> trigger;

    std::optional<Raw> read(const String & key, TransportAccess & access) override
    {
        auto observed = InMemoryBackend::read(key, access);
        if (key == watched_key && trigger)
            std::exchange(trigger, {})();
        return observed;
    }
};

}

/// A trip-and-rearm hidden inside the observation leaves the mount writable again, but NOT under the
/// generation this materialization was admitted under. The verdict points read that admission, so the
/// dependency proof is refused rather than handed back from an incarnation that has been superseded --
/// which is what would let a fenced-out build commit a manifest naming blobs it never legally observed.
TEST(CASPartWrite, DependencyProofIsRefusedAfterARearm)
{
    auto b = std::make_shared<RearmAfterMetaReadBackend>();
    auto s = openPool(b);
    const String payload = "dependency-proof-after-rearm";
    const UInt128 hash = u128Of(payload);
    const BlobRef ref = idOf(payload);

    /// Pre-seed a present body with no intent so the observation takes the ADOPT leg -- the leg whose only
    /// durable output is the dependency proof itself.
    const uint64_t header_len = s->poolMeta().blob_header_len;
    String raw_body(header_len, '\0');
    raw_body += payload;
    writeRawBlobBody(*b, s->layout(), hash, raw_body);

    auto build = precommittedBuildForPayload(s, RootNamespace{"srv1/rearm-proof"}, "part", payload);
    b->watched_key = *DB::Cas::tests::intentKeyOfCurrentBody(*b, s->layout(), ref);
    b->trigger = [&]
    {
        s->tripMountLost();
        DB::Cas::tests::rearmMountFenceAfterAnomalyForTest(s);
    };

    DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&]
    {
        build->putBlob(ref, BlobSource::fromString(payload));
    });
    EXPECT_TRUE(s->mayMutate())
        << "the mount is writable again: the refusal is about the generation the build was admitted "
           "under, not about the mount being closed";
}

/// Budget exhaustion: EVERY attempt is ambiguous and nothing ever lands. The controller reports the
/// uncertainty and `ensureBlobPresent` maps it to `NETWORK_ERROR` -- the same retryable
/// abort class stageManifest and the ref-log lane map their exhausted budgets to. Unlike the OLD
/// ABORTED mapping, putBlob's bounded condemned-churn loop (8 rounds) does NOT re-drive this: it only
/// catches ABORTED, so a NETWORK_ERROR escapes on the FIRST attempt -- desirable (no point hammering a
/// lost fence locally 8 times; the caller's own backoff, e.g. the merge queue's, is what should retry).
TEST(CASPartWrite, AmbiguousNonLandingPublicationStopsAtOuterBound)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-C";

    auto build = startBuildFor(s, ns, "part_blob_exhausted");
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
    build->precommitAdd(ns, "part_blob_exhausted", id);

    int payload_streams = 0;
    b->fault_count = 1000000;
    bool threw = false;
    try
    {
        build->putBlob(idOf(payload), countingSource(payload, payload_streams));
    }
    catch (const DB::Exception & e)
    {
        threw = true;
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
        EXPECT_NE(e.message().find("ambiguous"), String::npos) << e.message();
    }
    EXPECT_TRUE(threw);
    EXPECT_EQ(b->publish_stream_attempts, 8) << "the writer's correctness retry loop is bounded";
    EXPECT_EQ(b->blob_head_attempts, 8) << "every ambiguous retry is preceded by a new observation";
    EXPECT_EQ(payload_streams, 8);
}

namespace
{

/// Whether the lost response's copy landed.
class CASPartWriteAmbiguousCopy : public ::testing::TestWithParam<bool>
{
};

}

INSTANTIATE_TEST_SUITE_P(CASAckLoss, CASPartWriteAmbiguousCopy, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool> & param) { return param.param ? String("Landed") : String("Absent"); });

/// A server-side copy publication whose response is lost. The verbatim copy is spent either way. A landed copy
/// has no intent, so the next attempt adopts it; an absent one is republished by streaming the payload under a
/// fresh envelope.
TEST_P(CASPartWriteAmbiguousCopy, NextAttemptAfterTheLostResponse)
{
    const bool landed = GetParam();
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "staged-payload";
    /// The staging object: [pool-fixed-length envelope header][payload], promoted VERBATIM by the copy.
    const String staging_key = "p/staging/test/blob";
    const String staging_bytes = String(s->poolMeta().blob_header_len, 'h') + payload;
    {
        OperationForTest seed_op(*b);
        ASSERT_TRUE(std::holds_alternative<Committed>((*seed_op).create(staging_key, staging_bytes, Retry::once())));
    }

    auto build = startBuildFor(s, ns, "part_copy");
    const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
    build->precommitAdd(ns, "part_copy", id);

    BlobSource source;
    source.size = payload.size();
    source.server_side_copy_from = staging_key;
    source.open = [payload]() -> std::unique_ptr<DB::ReadBuffer>
    {
        return std::make_unique<DB::ReadBufferFromOwnString>(payload);
    };
    b->fault_count = 1;
    b->land_despite_fault = landed;
    const PutBlobResult res = build->putBlob(idOf(payload), std::move(source));
    EXPECT_EQ(res.size, payload.size());

    EXPECT_EQ(b->publish_copy_attempts, 1) << "only the first absent observation may select verbatim copy";
    EXPECT_EQ(b->blob_head_attempts, 2);
    const String key = s->layout().blobKey(idOf(payload));
    OperationForTest op(*b);
    const auto got = (*op).read(key, Retry::once());
    ASSERT_TRUE(got.has_value());
    if (landed)
    {
        EXPECT_EQ(b->publish_stream_attempts, 0) << "the landed copy has no intent, so the next attempt adopts it";
        EXPECT_EQ(got->bytes, staging_bytes);
    }
    else
    {
        EXPECT_EQ(b->publish_stream_attempts, 1) << "the absent retry must retag and stream";
        EXPECT_NE(got->bytes, staging_bytes);
        EXPECT_EQ(got->bytes.substr(s->poolMeta().blob_header_len), payload);
    }
}

namespace
{

/// Runs a side effect once, on the first read of the watched key, before that read is served.
class BeforeMetaReadBackend final : public InMemoryBackend
{
public:
    String watched_key;
    std::function<void()> trigger;

    std::optional<Raw> read(const String & key, TransportAccess & access) override
    {
        if (key == watched_key && trigger)
            std::exchange(trigger, {})();
        return InMemoryBackend::read(key, access);
    }
};

/// A present body and no marker, as a writer that crashed between its publication and its marker
/// create leaves them.
void seedBodyWithoutMarker(Backend & backend, const PoolPtr & store, const String & payload)
{
    String raw_body(store->poolMeta().blob_header_len, '\0');
    raw_body += payload;
    writeRawBlobBody(backend, store->layout(), u128Of(payload), raw_body);
}

BlobUploadResult uploadOnce(const PartWriteTxnPtr & build, const BlobRef & ref, const String & payload)
{
    return build->uploadBlobDetached(BlobUploadRequest{ref, BlobSource::fromString(payload), payload.size()});
}

}

TEST(CASPartWriteTxnIntentRace, BodyDeletedAfterHeadStillMeetsItsIntent)
{
    auto b = std::make_shared<BeforeMetaReadBackend>();
    auto s = openPool(b);
    const String payload = "body-deleted-after-head";
    const BlobRef ref = idOf(payload);
    const String blob_key = s->layout().blobKey(ref);
    seedBodyWithoutMarker(*b, s, payload);
    DB::Cas::tests::plantIntentForCurrentBody(*b, s->layout(), ref);
    const Etag condemned_token = [&]
    {
        OperationForTest op(*b);
        return (*op).head(blob_key, Retry::once()).value().etag;
    }();

    /// GC deletes the body between the writer's `HEAD` and its intent read; the intent outlives the body.
    auto build = precommittedBuildForPayload(s, RootNamespace{"srv1/intent-race"}, "part", payload);
    bool fired = false;
    b->watched_key = *DB::Cas::tests::intentKeyOfCurrentBody(*b, s->layout(), ref);
    b->trigger = [&]
    {
        fired = true;
        OperationForTest op(*b);
        ASSERT_EQ((*op).remove(blob_key, condemned_token, Retry::once()), Removal::Removed);
    };

    const BlobUploadResult result = uploadOnce(build, ref, payload);
    ASSERT_TRUE(fired) << "the writer never read the intent after its `HEAD`";

    EXPECT_EQ(result.diagnostics.action, BlobMaterializationAction::Published) << "adopted a deleted body";
    EXPECT_EQ(result.diagnostics.reason, std::optional<BlobPublicationReason>(BlobPublicationReason::IntentPresent));
    OperationForTest op(*b);
    const auto head = (*op).head(blob_key, Retry::once());
    ASSERT_TRUE(head.has_value()) << "the writer's dependency names an absent body";
    EXPECT_NE(tokenText(head->etag), tokenText(condemned_token));

    /// GC's exact-token delete of the condemned incarnation, replayed late, misses the fresh body.
    EXPECT_EQ((*op).remove(blob_key, condemned_token, Retry::once()), Removal::Mismatch);
    EXPECT_TRUE((*op).head(blob_key, Retry::once()).has_value());
}

namespace
{

String stageManifestFailureText(PartWriteTxn & build)
{
    try
    {
        build.stageManifest({blobManifestEntry("a.bin", "a")});
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
        return e.message();
    }
    ADD_FAILURE() << "expected DB::Exception";
    return {};
}

}

/// Every give-up shape of a manifest PUT says whether the body may have landed: only a sent attempt can
/// make it UNCERTAIN, and a refused or unsent one never claims it might have landed.
TEST(CASPartWriteTxn, StageManifestGiveUpTextCoversEveryOutcome)
{
    using Why = GaveUp::Why;
    using Source = GaveUp::Source;
    struct Case
    {
        GaveUp gave_up;
        const char * says;
        bool uncertain;
    };
    const std::vector<Case> cases{
        {{.why = Why::FenceLost, .deadline_source = Source::Policy, .sent_any = false, .last_seen = NotObserved{}},
         "was refused: this server no longer holds the mount", false},
        {{.why = Why::FenceLost, .deadline_source = Source::Policy, .sent_any = true, .last_seen = NotObserved{},
          .attempts_sent = 2},
         "was refused: this server no longer holds the mount", false},
        {{.why = Why::Deadline, .deadline_source = Source::Policy, .sent_any = true, .last_seen = NotObserved{},
          .attempts_sent = 3},
         "3 attempt(s) sent, none conclusive by the policy deadline", true},
        {{.why = Why::Deadline, .deadline_source = Source::Lease, .sent_any = true, .last_seen = NotObserved{},
          .attempts_sent = 4},
         "4 attempt(s) sent, none conclusive by the lease deadline", true},
        {{.why = Why::Deadline, .deadline_source = Source::Lease, .sent_any = false, .last_seen = NotObserved{}},
         "was not sent: the mount lease has too little time left", false},
        {{.why = Why::Deadline, .deadline_source = Source::Policy, .sent_any = false, .last_seen = NotObserved{}},
         "was not sent: the request window ran out before the first attempt", false},
        {{.why = Why::Unresolved, .deadline_source = Source::Policy, .sent_any = true, .last_seen = NotObserved{},
          .attempts_sent = 5},
         "5 attempt(s) sent and the resolving read did not complete (nothing observed)", true},
        {{.why = Why::Unresolved, .deadline_source = Source::Policy, .sent_any = true, .last_seen = ProvenAbsent{},
          .attempts_sent = 1},
         "1 attempt(s) sent and not sent again after the resolving read found absent", true},
        {{.why = Why::Unresolved, .deadline_source = Source::Policy, .sent_any = false, .last_seen = ProvenAbsent{}},
         "was not sent: a read of the current object did not complete (absent)", false},
    };
    for (const Case & c : cases)
    {
        const String text = describeManifestPutGiveUp(c.gave_up);
        EXPECT_NE(text.find(c.says), String::npos) << text;
        EXPECT_EQ(text.find("UNCERTAIN") != String::npos, c.uncertain) << text;
        EXPECT_EQ(text.find("may have landed") != String::npos, c.uncertain) << text;
    }
}

/// A manifest PUT refused by the lease margin never reached the store, so the text must not claim
/// the body may have landed.
TEST(CASPartWriteTxn, StageManifestNotSentUnderDrainedLeaseSaysNotSent)
{
    auto b = std::make_shared<InMemoryBackend>();
    const auto boot_ms = std::make_shared<std::atomic<uint64_t>>(0);
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.boot_ms_fn = [boot_ms] { return boot_ms->load(); };
    const uint64_t lease_ms = static_cast<uint64_t>(config.mount_lease_ttl_ms.count());
    const uint64_t margin_ms = config.cas_request_budget.lease_safety_margin_ms;
    auto s = Pool::open(b, std::move(config));
    useVirtualMountRequestClock(s);

    /// Inside the safety margin, still before the lease deadline.
    boot_ms->store(lease_ms - margin_ms / 2);

    auto build = startBuildFor(s, RootNamespace{"srv/tbl"}, "part_drained");
    const String text = stageManifestFailureText(*build);
    EXPECT_NE(text.find("was not sent"), String::npos) << text;
    EXPECT_EQ(text.find("UNCERTAIN"), String::npos) << text;
}

/// A manifest PUT that was sent, and whose every answer was lost, may have landed: the text says
/// so and counts the attempts.
TEST(CASPartWriteTxn, StageManifestSentThenGaveUpSaysUncertain)
{
    auto b = std::make_shared<ManifestPutFaultBackend>();
    auto s = openPool(b);
    useVirtualMountRequestClock(s, /*step_ms=*/10'000);
    b->fault_count = 1000000;
    b->attempt_cap = 100;

    auto build = startBuildFor(s, RootNamespace{"srv/tbl"}, "part_uncertain");
    const String text = stageManifestFailureText(*build);
    ASSERT_GT(b->put_attempts, 1);
    EXPECT_NE(text.find("UNCERTAIN"), String::npos) << text;
    EXPECT_NE(text.find(fmt::format("{} attempt(s) sent", b->put_attempts)), String::npos) << text;
}

namespace
{

/// Runs `body` on a fresh thread with a `ThreadStatus` and a killable query attached, and returns the
/// code `body` threw, or 0.
int codeOnQueryThread(const std::function<void(DB::Cas::tests::CasKillableQuery &)> & body)
{
    int code = 0;
    std::thread worker([&]
    {
        DB::ThreadStatus thread_status;
        DB::Cas::tests::CasKillableQuery query(getContext().context);
        try
        {
            body(query);
        }
        catch (const DB::Exception & e)
        {
            code = e.code();
        }
        catch (...)
        {
            code = -1;
        }
    });
    worker.join();
    return code;
}

enum class StopBeforeSwap : uint8_t { Query, Background, LeaseLoss };

/// Stops the owner after the upload and before its result is recorded, on the fan-out merge and on the serial path.
void expectStopBeforeDependencySwap(std::initializer_list<StopBeforeSwap> stop_kinds)
{
    using Stop = StopBeforeSwap;
    for (const bool fanout : {true, false})
    {
        for (const Stop stop_kind : stop_kinds)
        {
            const char * stop_name = stop_kind == Stop::Query ? "query kill"
                : stop_kind == Stop::Background                ? "background stop"
                                                               : "lease loss";
            SCOPED_TRACE(fmt::format("{} path, {}", fanout ? "fan-out" : "serial", stop_name));
            auto b = std::make_shared<InMemoryBackend>();
            auto s = openPool(b);
            const String payload = "stop-before-dependency-swap";
            const BlobRef ref = idOf(payload);
            auto build = precommittedBuildForPayload(s, RootNamespace{"srv1/stop-before-swap"}, "part", payload);
            const auto deps_before = build->depsSnapshotForTest();

            const int code = codeOnQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
            {
                std::atomic<bool> background_stopped{false};
                const auto background = DB::Cas::OwnerScope::background([&]
                {
                    if (background_stopped.load())
                        throw DB::Exception(DB::ErrorCodes::ABORTED, "background owner stopped");
                });
                const auto stop = [&]
                {
                    switch (stop_kind)
                    {
                        case Stop::Query:
                            query.kill();
                            return;
                        case Stop::Background:
                            background_stopped = true;
                            return;
                        case Stop::LeaseLoss:
                            s->tripMountLost();
                            DB::Cas::tests::rearmMountFenceAfterAnomalyForTest(s);
                            return;
                    }
                };
                if (fanout)
                {
                    const BlobUploadResult result
                        = build->uploadBlobDetached(BlobUploadRequest{ref, BlobSource::fromString(payload), payload.size()});
                    build->setAdoptionHookForTest([&](size_t) { stop(); });
                    build->mergeBlobUploadResults(std::span<const BlobUploadResult>(&result, 1));
                }
                else
                {
                    build->setAdoptionHookForTest([&](size_t) { stop(); });
                    (void)build->putBlob(ref, BlobSource::fromString(payload));
                }
            });

            switch (stop_kind)
            {
                case Stop::Query:
                    EXPECT_EQ(code, 0) << "a killed query's adoption proceeds";
                    EXPECT_NE(build->depsSnapshotForTest(), deps_before) << "the uploaded body was not adopted";
                    EXPECT_NE(build->dependencyProof(ref), std::nullopt);
                    break;
                case Stop::Background:
                case Stop::LeaseLoss:
                    EXPECT_EQ(code, stop_kind == Stop::Background ? DB::ErrorCodes::ABORTED : DB::ErrorCodes::NETWORK_ERROR);
                    EXPECT_EQ(build->depsSnapshotForTest(), deps_before) << "the dependency was adopted after the stop";
                    EXPECT_EQ(build->dependencyProof(ref), std::nullopt);
                    break;
            }
        }
    }
}

}

/// A background stop or a lease loss that lands before the dependency swap leaves the build without the dependency.
TEST(CASPartWrite, BackgroundStopOrLeaseLossBeforeDependencySwapSkipsAdoption)
{
    expectStopBeforeDependencySwap({StopBeforeSwap::Background, StopBeforeSwap::LeaseLoss});
}

/// Adoption sends nothing and is no safe point, so a killed query adopts the body it uploaded.
TEST(CASPartWrite, KilledQueryAdoptsTheUploadedBody)
{
    expectStopBeforeDependencySwap({StopBeforeSwap::Query});
}

/// The body landed and its reply was lost while the query timed out. The stop ends the upload with the
/// publication's own failure: no further publication, and no observation that would adopt the landed body. A
/// failure that is not a `std::exception` passes the request engine unclassified, so both exception types are
/// covered.
TEST(CASPartWrite, OwnerTimeoutAfterLandedBodyIsNotAdopted)
{
    for (const bool std_exception : {true, false})
    {
        SCOPED_TRACE(std_exception ? "std::exception" : "not a std::exception");
        auto b = std::make_shared<BlobPutFaultBackend>();
        auto s = openBlobFaultPool(b);
        const RootNamespace ns{"srv/tbl"};
        const String payload = "blob-payload-owner-timeout";
        auto build = startBuildFor(s, ns, "part_owner_timeout");
        const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
        build->precommitAdd(ns, "part_owner_timeout", id);

        b->fault_count = 1;
        b->land_despite_fault = true;
        b->fault_is_not_std_exception = !std_exception;
        const int code = codeOnQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
        {
            b->on_publish = [&]
            {
                query.kill(std::make_exception_ptr(DB::Exception(DB::ErrorCodes::TIMEOUT_EXCEEDED, "the query's timeout")));
            };
            (void)build->putBlob(idOf(payload), BlobSource::fromString(payload));
        });
        b->on_publish = {};

        EXPECT_EQ(code, -1) << "the lost reply's own exception, which is not a DB::Exception, not the query's timeout";
        EXPECT_EQ(b->publish_stream_attempts, 1) << "no further publication";
        EXPECT_EQ(b->blob_head_attempts, 1) << "the landed body was observed again";
        EXPECT_EQ(build->dependencyProof(idOf(payload)), std::nullopt) << "the landed body was adopted";
        OperationForTest op(*b);
        EXPECT_TRUE((*op).head(s->layout().blobKey(idOf(payload)), Retry::once()).has_value())
            << "the landed body stays as debris";
    }
}

/// A publication that failed while the query was live, then a kill in the pause before the retry: the retry's
/// `HEAD` is not sent, and the upload ends with the failed publication's own error, not the query's.
TEST(CASPartWrite, KillInPublicationRetryPauseKeepsThePublicationFailure)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-kill-in-retry-pause";
    auto build = startBuildFor(s, ns, "part_kill_in_pause");
    build->precommitAdd(ns, "part_kill_in_pause", build->stageManifest({blobManifestEntry("a.bin", payload)}));
    b->fault_count = 1;

    String failure;
    std::thread killed([&]
    {
        DB::ThreadStatus thread_status;
        DB::Cas::tests::CasKillableQuery query(getContext().context);
        s->mountRequests().setSleepFnForTest([&](uint64_t)
        {
            if (b->publish_stream_attempts > 0)
                query.kill();
        });
        try
        {
            (void)build->putBlob(idOf(payload), BlobSource::fromString(payload));
        }
        catch (...)
        {
            failure = DB::getCurrentExceptionMessage(/*with_stacktrace=*/false);
        }
        s->mountRequests().setSleepFnForTest([](uint64_t) {});
    });
    killed.join();

    EXPECT_NE(failure.find("simulated ambiguous publication"), String::npos) << failure;
    EXPECT_EQ(b->blob_head_attempts, 1) << "the retry's HEAD was sent after the kill";
    EXPECT_EQ(b->publish_stream_attempts, 1);
    EXPECT_EQ(build->dependencyProof(idOf(payload)), std::nullopt);
}

#if USE_AWS_S3
/// A credential refusal of a publication, then a kill in the pause before the retry: the upload ends as retry-later
/// carrying the refusal, not with the raw refusal, which would read as damage.
TEST(CASPartWrite, KillBeforeAPublicationsCredentialRetryEndsAsRetryLater)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "blob-payload-kill-before-credential-retry";
    auto build = startBuildFor(s, ns, "part_kill_before_credential_retry");
    build->precommitAdd(ns, "part_kill_before_credential_retry",
        build->stageManifest({blobManifestEntry("a.bin", payload)}));
    b->fault_count = 1;
    b->fault = std::make_exception_ptr(
        DB::S3Exception("the store answered AccessDenied", Aws::S3::S3Errors::ACCESS_DENIED, "AccessDenied"));

    int code = 0;
    String failure;
    std::thread killed([&]
    {
        DB::ThreadStatus thread_status;
        DB::Cas::tests::CasKillableQuery query(getContext().context);
        s->mountRequests().setSleepFnForTest([&](uint64_t)
        {
            if (b->publish_stream_attempts > 0)
                query.kill();
        });
        try
        {
            (void)build->putBlob(idOf(payload), BlobSource::fromString(payload));
        }
        catch (const DB::Exception & e)
        {
            code = e.code();
            failure = e.message();
        }
        s->mountRequests().setSleepFnForTest([](uint64_t) {});
    });
    killed.join();

    EXPECT_EQ(code, DB::ErrorCodes::NETWORK_ERROR) << failure;
    EXPECT_NE(failure.find("the store answered AccessDenied"), String::npos) << failure;
    EXPECT_NE(failure.find("credential retry"), String::npos) << failure;
    EXPECT_EQ(b->publish_stream_attempts, 1);
    EXPECT_EQ(build->dependencyProof(idOf(payload)), std::nullopt);
}

/// A credential refusal of a publication whose query was killed during it ends as retry-later carrying the refusal,
/// as a kill in the pause does. A query's stored cause stays the same object, even a credential-class one.
TEST(CASPartWrite, KillDuringAPublicationsCredentialRefusalEndsAsRetryLater)
{
    for (const bool stored_cause : {false, true})
    {
        SCOPED_TRACE(stored_cause ? "the query's stored cause" : "the store's refusal");
        auto b = std::make_shared<BlobPutFaultBackend>();
        auto s = openBlobFaultPool(b);
        const RootNamespace ns{"srv/tbl"};
        const String payload = "blob-payload-kill-during-credential-refusal";
        auto build = startBuildFor(s, ns, "part_kill_during_credential_refusal");
        build->precommitAdd(ns, "part_kill_during_credential_refusal",
            build->stageManifest({blobManifestEntry("a.bin", payload)}));
        b->fault_count = 1;
        b->fault = std::make_exception_ptr(DB::S3Exception(
            stored_cause ? "the query's stored cause" : "the store answered AccessDenied", Aws::S3::S3Errors::ACCESS_DENIED,
            "AccessDenied"));

        int code = 0;
        String failure;
        std::exception_ptr caught;
        std::thread killed([&]
        {
            DB::ThreadStatus thread_status;
            DB::Cas::tests::CasKillableQuery query(getContext().context);
            b->on_publish = [&] { query.kill(stored_cause ? b->fault : nullptr); };
            try
            {
                (void)build->putBlob(idOf(payload), BlobSource::fromString(payload));
            }
            catch (const DB::Exception & e)
            {
                code = e.code();
                failure = e.message();
                caught = std::current_exception();
            }
        });
        killed.join();

        EXPECT_EQ(b->publish_stream_attempts, 1);
        EXPECT_EQ(build->dependencyProof(idOf(payload)), std::nullopt);
        if (stored_cause)
        {
            EXPECT_EQ(caught, b->fault) << "the stored cause was replaced: " << failure;
            continue;
        }
        EXPECT_EQ(code, DB::ErrorCodes::NETWORK_ERROR) << failure;
        EXPECT_NE(failure.find("the store answered AccessDenied"), String::npos) << failure;
        EXPECT_NE(failure.find("credential retry"), String::npos) << failure;
    }
}
#endif

/// The serial upload of a killed query sends its `HEAD`. When it finds no reusable body, the upload ends with the
/// query's error before the publication starts; a reusable body is adopted, since adoption starts no new work.
TEST(CASPartWrite, KilledQuerysUploadStartsNoPublication)
{
    for (const bool body_present : {false, true})
    {
        SCOPED_TRACE(body_present ? "a reusable body is present" : "no body");
        auto b = std::make_shared<BlobPutFaultBackend>();
        auto s = openBlobFaultPool(b);
        const RootNamespace ns{"srv/tbl"};
        const String payload = "blob-payload-killed-before-publication";
        if (body_present)
        {
            auto earlier = startBuildFor(s, ns, "part_earlier");
            earlier->precommitAdd(ns, "part_earlier", earlier->stageManifest({blobManifestEntry("a.bin", payload)}));
            (void)earlier->putBlob(idOf(payload), BlobSource::fromString(payload));
        }
        auto build = startBuildFor(s, ns, "part_killed");
        const ManifestId id = build->stageManifest({blobManifestEntry("a.bin", payload)});
        build->precommitAdd(ns, "part_killed", id);
        const int publications_before = b->publish_stream_attempts;
        const int heads_before = b->blob_head_attempts;

        const int code = codeOnQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
        {
            query.kill();
            (void)build->putBlob(idOf(payload), BlobSource::fromString(payload));
        });

        EXPECT_EQ(b->blob_head_attempts - heads_before, 1) << "the HEAD is a first attempt, sent for a killed query";
        EXPECT_EQ(b->publish_stream_attempts, publications_before) << "a publication started after the kill";
        if (body_present)
        {
            EXPECT_EQ(code, 0);
            EXPECT_NE(build->dependencyProof(idOf(payload)), std::nullopt) << "the reusable body was not adopted";
        }
        else
        {
            EXPECT_EQ(code, DB::ErrorCodes::QUERY_WAS_CANCELLED);
            EXPECT_EQ(build->dependencyProof(idOf(payload)), std::nullopt);
        }
    }
}

namespace
{

uint64_t objectEvent(ProfileEvents::Event event)
{
    return ProfileEvents::global_counters[event];
}

/// A committed part over `payload` in the shared pool, so another build can adopt its blob through the manifest.
void seedCommittedBlob(const PoolPtr & s, const String & payload)
{
    const RootNamespace seed_ns{"srv1/events-trusted-seed"};
    auto seed = startBuildFor(s, seed_ns, "part");
    const ManifestId seed_manifest = durablyPrecommit(seed, seed_ns, "part", {blobManifestEntryStreaming("data.bin", payload)});
    seed->putBlob(streamRefOf(payload), BlobSource::fromString(payload));
    seed->promote(seed_ns, "part", seed->buildId(), seed_manifest);
}

/// Promotes a build whose manifest names the seeded blob once per path in `paths`, every entry adopted by trust.
void promoteTrustedEntries(const PoolPtr & s, const String & payload, const std::vector<String> & paths)
{
    const RootNamespace ns{"srv1/events-trusted"};
    auto build = startBuildFor(s, ns, "part_1");
    std::vector<ManifestEntry> entries;
    for (const String & path : paths)
    {
        entries.push_back(blobManifestEntryStreaming(path, payload));
        build->adoptEvidence(entries.back());
    }
    const ManifestId id = durablyPrecommit(build, ns, "part_1", entries);
    build->promote(ns, "part_1", build->buildId(), id);
}

}

TEST(CASObjectEvents, TrustedBlobCountsAsReused)
{
    const String payload = "events-trusted-payload";
    auto s = openPool(std::make_shared<InMemoryBackend>());
    seedCommittedBlob(s, payload);
    const uint64_t reused_before = objectEvent(ProfileEvents::CASBlobsReused);
    const uint64_t reused_bytes_before = objectEvent(ProfileEvents::CASBlobsReusedBytes);
    const uint64_t written_before = objectEvent(ProfileEvents::CASBlobsWritten);

    promoteTrustedEntries(s, payload, {"data.bin"});

    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsReused) - reused_before, 1u);
    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsReusedBytes) - reused_bytes_before, payload.size());
    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsWritten) - written_before, 0u);
}

TEST(CASObjectEvents, TrustedDuplicateEntriesEachCount)
{
    const String payload = "events-trusted-duplicate-payload";
    auto s = openPool(std::make_shared<InMemoryBackend>());
    seedCommittedBlob(s, payload);
    const uint64_t reused_before = objectEvent(ProfileEvents::CASBlobsReused);
    const uint64_t reused_bytes_before = objectEvent(ProfileEvents::CASBlobsReusedBytes);

    promoteTrustedEntries(s, payload, {"a.bin", "b.bin"});

    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsReused) - reused_before, 2u);
    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsReusedBytes) - reused_bytes_before, 2 * payload.size());
}

/// Two queries promote in one ref lane, and the first one's flush builds the second one's promotion: each query
/// is charged with its own reused blobs.
TEST(CASObjectEvents, TrustedReuseIsChargedToThePromotingQuery)
{
    const String payload = "events-trusted-lane-payload";
    auto s = openPool(std::make_shared<InMemoryBackend>());
    seedCommittedBlob(s, payload);
    const RootNamespace ns{"srv1/events-trusted-lane"};

    struct Promoter
    {
        std::vector<String> paths;
        std::promise<void> precommitted;
        bool precommitted_set = false;
        std::promise<void> go;
        bool go_set = false;
        uint64_t reused = 0;
        uint64_t reused_bytes = 0;
        std::exception_ptr error;
        std::thread thread;
    };
    Promoter leader;
    leader.paths = {"a.bin"};
    Promoter follower;
    follower.paths = {"a.bin", "b.bin", "c.bin"};

    const auto run = [&s, &ns, &payload](Promoter & p, const String & ref)
    {
        p.thread = std::thread([&p, &s, &ns, &payload, ref]
        {
            std::optional<DB::ThreadStatus> thread_status;
            thread_status.emplace();
            DB::Cas::tests::CasKillableQuery query(getContext().context);
            try
            {
                auto build = startBuildFor(s, ns, ref);
                std::vector<ManifestEntry> entries;
                for (const String & path : p.paths)
                {
                    entries.push_back(blobManifestEntryStreaming(path, payload));
                    build->adoptEvidence(entries.back());
                }
                const ManifestId id = durablyPrecommit(build, ns, ref, entries);
                p.precommitted_set = true;
                p.precommitted.set_value();
                p.go.get_future().wait();
                build->promote(ns, ref, build->buildId(), id);
            }
            catch (...)
            {
                p.error = std::current_exception();
                /// The main thread waits for this signal; a failed worker must not leave it waiting.
                if (!p.precommitted_set)
                    p.precommitted.set_value();
            }
            p.reused = query.group->performance_counters[ProfileEvents::CASBlobsReused];
            p.reused_bytes = query.group->performance_counters[ProfileEvents::CASBlobsReusedBytes];
        });
    };
    run(leader, "part_leader");
    run(follower, "part_follower");
    /// A failing run must end in a failure, not wait for the job timeout: on a missed signal both workers are
    /// released and joined before the test fails.
    constexpr auto kSignalWait = std::chrono::seconds(30);
    const auto release_and_join = [&]
    {
        for (Promoter * p : {&leader, &follower})
            if (!std::exchange(p->go_set, true))
                p->go.set_value();
        leader.thread.join();
        follower.thread.join();
        s->setRefPreCarveHookForTest(nullptr);
    };
    auto leader_precommitted = leader.precommitted.get_future();
    auto follower_precommitted = follower.precommitted.get_future();
    if (leader_precommitted.wait_for(kSignalWait) != std::future_status::ready
        || follower_precommitted.wait_for(kSignalWait) != std::future_status::ready
        || leader.error || follower.error)
    {
        release_and_join();
        FAIL() << "a promoter did not reach its precommit";
    }

    /// The leader's flush waits before its carve until the follower's promotion is queued behind it.
    auto entered = std::make_shared<std::promise<void>>();
    auto entered_future = entered->get_future();
    auto queued_behind = std::make_shared<std::atomic<bool>>(false);
    s->setRefPreCarveHookForTest([s, ns, entered, queued_behind, first = std::make_shared<std::atomic<bool>>(true)]
    {
        if (!first->exchange(false))
            return;
        entered->set_value();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (s->refQueuePendingForTest(ns) < 2 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        queued_behind->store(s->refQueuePendingForTest(ns) >= 2);
    });
    leader.go_set = true;
    leader.go.set_value();
    if (entered_future.wait_for(kSignalWait) != std::future_status::ready)
    {
        release_and_join();
        FAIL() << "the leader's flush never reached its pre-carve hook";
    }
    follower.go_set = true;
    follower.go.set_value();
    leader.thread.join();
    follower.thread.join();
    s->setRefPreCarveHookForTest(nullptr);

    ASSERT_FALSE(leader.error);
    ASSERT_FALSE(follower.error);
    ASSERT_TRUE(queued_behind->load()) << "the follower's promotion was not queued behind the leader's flush";
    EXPECT_EQ(leader.reused, 1u);
    EXPECT_EQ(leader.reused_bytes, payload.size());
    EXPECT_EQ(follower.reused, 3u);
    EXPECT_EQ(follower.reused_bytes, 3 * payload.size());
}

/// A landed publication whose answer was lost: the next attempt finds the body present and adopts it, and a present
/// body does not say who published it.
TEST(CASObjectEvents, LostPublicationAnswerCountsAsReusedForStreaming)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "events-landed-streaming";
    auto build = startBuildFor(s, ns, "part_landed");
    build->precommitAdd(ns, "part_landed", build->stageManifest({blobManifestEntry("a.bin", payload)}));
    const uint64_t written_before = objectEvent(ProfileEvents::CASBlobsWritten);
    const uint64_t reused_before = objectEvent(ProfileEvents::CASBlobsReused);

    int payload_streams = 0;
    b->fault_count = 1;
    b->land_despite_fault = true;
    (void)build->putBlob(idOf(payload), countingSource(payload, payload_streams));

    ASSERT_EQ(b->publish_stream_attempts, 1);
    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsWritten) - written_before, 0u);
    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsReused) - reused_before, 1u);
}

TEST(CASObjectEvents, LostPublicationAnswerCountsAsReusedForServerSideCopy)
{
    auto b = std::make_shared<BlobPutFaultBackend>();
    auto s = openBlobFaultPool(b);
    const RootNamespace ns{"srv/tbl"};
    const String payload = "events-landed-copy";
    const String staging_key = "p/staging/test/events-blob";
    {
        OperationForTest seed_op(*b);
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*seed_op).create(staging_key, String(s->poolMeta().blob_header_len, 'h') + payload, Retry::once())));
    }
    auto build = startBuildFor(s, ns, "part_copy");
    build->precommitAdd(ns, "part_copy", build->stageManifest({blobManifestEntry("a.bin", payload)}));
    BlobSource source;
    source.size = payload.size();
    source.server_side_copy_from = staging_key;
    source.open = [payload]() -> std::unique_ptr<DB::ReadBuffer> { return std::make_unique<DB::ReadBufferFromOwnString>(payload); };
    const uint64_t written_before = objectEvent(ProfileEvents::CASBlobsWritten);
    const uint64_t reused_before = objectEvent(ProfileEvents::CASBlobsReused);

    b->fault_count = 1;
    b->land_despite_fault = true;
    (void)build->putBlob(idOf(payload), std::move(source));

    ASSERT_EQ(b->publish_copy_attempts, 1);
    ASSERT_EQ(b->publish_stream_attempts, 0);
    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsWritten) - written_before, 0u);
    EXPECT_EQ(objectEvent(ProfileEvents::CASBlobsReused) - reused_before, 1u);
}

namespace
{

/// A build whose `PartWriteInfo` names its namespace explicitly, as the wiring does.
PartWriteTxnPtr startWiredBuild(const PoolPtr & s, const RootNamespace & ns, const String & ref)
{
    return s->beginPartWrite(PartWriteInfo{.intended_ref = ns.string() + "/" + ref, .intended_namespace = ns});
}

ManifestEntry inlineManifestEntry(const String & path, const String & bytes)
{
    ManifestEntry e;
    e.path = path;
    e.placement = EntryPlacement::Inline;
    e.inline_bytes = bytes;
    return e;
}

size_t rowsOf(const DB::Cas::tests::SharedEventLog & events, CasLogEventType type)
{
    return std::ranges::count_if(events.snapshot(), [&](const CasEvent & e) { return e.event_type == type; });
}

std::shared_ptr<DB::Cas::tests::SharedEventLog> captureEvents(const PoolPtr & s)
{
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    s->setEventSink([events](CasEvent e) { events->push(std::move(e)); });
    return events;
}

}

namespace
{

/// A pool, a build with a durable precommit for `payload`, and the part the blob belongs to.
struct BlobProbeFixture
{
    std::shared_ptr<BlobPutFaultBackend> backend = std::make_shared<BlobPutFaultBackend>();
    PoolPtr pool;
    PartWriteTxnPtr build;

    explicit BlobProbeFixture(const String & payload, uint64_t clock_step_ms = 0)
    {
        pool = openBlobFaultPool(backend);
        if (clock_step_ms)
            useVirtualMountRequestClock(pool, clock_step_ms);
        const RootNamespace ns{"srv/tbl"};
        build = startBuildFor(pool, ns, "part_probe");
        build->precommitAdd(ns, "part_probe", build->stageManifest({blobManifestEntry("a.bin", payload)}));
    }
};

/// The `ProbeRows` of `events`, with the invariants every `BlobProbe` row shares checked on the way.
std::vector<CasEvent> probeRows(const DB::Cas::tests::SharedEventLog & events, const String & payload, const PoolPtr & pool)
{
    const std::vector<CasEvent> rows = events.typed(CasLogEventType::BlobProbe);
    for (const CasEvent & row : rows)
    {
        EXPECT_EQ(row.blob_hash, blobIdOf(BlobRef{BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(payload))}));
        EXPECT_EQ(row.object_key, pool->layout().blobKey(idOf(payload)));
        EXPECT_TRUE(row.duration_microseconds.has_value());
        EXPECT_FALSE(row.build_id.empty());
    }
    return rows;
}

}

TEST(CASPartWriteTxn, BlobProbeRowWhenHeadRetried)
{
    const String payload = "probe-retried-payload";
    BlobProbeFixture f(payload);
    auto events = captureEvents(f.pool);
    f.backend->head_fault_count = 1;

    int streams = 0;
    (void)f.build->putBlob(idOf(payload), countingSource(payload, streams));
    f.pool->setEventSink(nullptr);

    const auto rows = probeRows(*events, payload, f.pool);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].status, CasEventStatus::Ok);
    EXPECT_EQ(rows[0].reason, CasReasonCode::AttemptRetried);
    EXPECT_EQ(rows[0].attempts, std::optional<UInt64>(2));
    EXPECT_EQ(rows[0].error_code, 0);
    EXPECT_TRUE(rows[0].error.empty());
    EXPECT_EQ(f.backend->blob_head_attempts, 2);
    const auto writes = events->typed(CasLogEventType::BlobWrite);
    ASSERT_EQ(writes.size(), 1u);
    EXPECT_EQ(writes[0].attempts, std::optional<UInt64>(1));
}

TEST(CASPartWriteTxn, NoBlobProbeRowOnFirstAttemptHead)
{
    const String payload = "probe-first-attempt-payload";

    /// (b) body absent, first-attempt answer 404.
    {
        BlobProbeFixture f(payload);
        auto events = captureEvents(f.pool);
        int streams = 0;
        (void)f.build->putBlob(idOf(payload), countingSource(payload, streams));
        EXPECT_TRUE(events->typed(CasLogEventType::BlobProbe).empty());
        EXPECT_EQ(rowsOf(*events, CasLogEventType::BlobWrite), 1u);

        /// (a) the same body is now present: first-attempt answer 200.
        auto reused = captureEvents(f.pool);
        (void)f.build->putBlob(idOf(payload), countingSource(payload, streams));
        f.pool->setEventSink(nullptr);
        EXPECT_TRUE(reused->typed(CasLogEventType::BlobProbe).empty());
        EXPECT_EQ(rowsOf(*reused, CasLogEventType::BlobReuse), 1u);
    }

    /// (c) seven lost publications: eight iterations, each with a first-attempt `HEAD`.
    {
        BlobProbeFixture f(payload);
        auto events = captureEvents(f.pool);
        f.backend->fault_count = 7;
        int streams = 0;
        (void)f.build->putBlob(idOf(payload), countingSource(payload, streams));
        f.pool->setEventSink(nullptr);
        EXPECT_EQ(f.backend->blob_head_attempts, 8);
        EXPECT_TRUE(events->typed(CasLogEventType::BlobProbe).empty());
    }

    /// (d) the same, with one retried `HEAD` in the second iteration: one row, with that request's count only.
    {
        BlobProbeFixture f(payload);
        auto events = captureEvents(f.pool);
        f.backend->fault_count = 7;
        f.backend->head_fault_skip = 1;
        f.backend->head_fault_count = 1;
        int streams = 0;
        (void)f.build->putBlob(idOf(payload), countingSource(payload, streams));
        f.pool->setEventSink(nullptr);
        EXPECT_EQ(f.backend->blob_head_attempts, 9);
        const auto rows = probeRows(*events, payload, f.pool);
        ASSERT_EQ(rows.size(), 1u);
        EXPECT_EQ(rows[0].attempts, std::optional<UInt64>(2));
    }
}

namespace
{

struct ProbeFailure
{
    int code = 0;
    String message;
};

/// Runs an upload whose every blob `HEAD` times out, with `sink` installed after the precommit.
ProbeFailure failedProbeUpload(
    const String & payload, std::function<void(const PoolPtr &)> install_sink, size_t * heads_sent = nullptr)
{
    BlobProbeFixture f(payload, /*clock_step_ms=*/10'000);
    f.backend->head_fault_count = -1;
    install_sink(f.pool);
    ProbeFailure failure;
    int streams = 0;
    try
    {
        (void)f.build->putBlob(idOf(payload), countingSource(payload, streams));
        ADD_FAILURE() << "the upload must fail";
    }
    catch (const DB::Exception & e)
    {
        failure.code = e.code();
        failure.message = e.message();
    }
    f.pool->setEventSink(nullptr);
    if (heads_sent)
        *heads_sent = static_cast<size_t>(f.backend->blob_head_attempts);
    return failure;
}

}

TEST(CASPartWriteTxn, BlobProbeFailedRowAndTheOriginalExceptionPropagates)
{
    const String payload = "probe-gave-up-payload";
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    size_t heads = 0;
    const ProbeFailure recorded = failedProbeUpload(
        payload, [&](const PoolPtr & pool) { pool->setEventSink([events](CasEvent e) { events->push(std::move(e)); }); }, &heads);

    EXPECT_EQ(recorded.code, DB::ErrorCodes::NETWORK_ERROR);
    ASSERT_GE(heads, 2u);
    const auto rows = events->typed(CasLogEventType::BlobProbe);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].status, CasEventStatus::Failed);
    EXPECT_EQ(rows[0].reason, CasReasonCode::RequestDeadlineExceeded);
    EXPECT_EQ(rows[0].attempts, std::optional<UInt64>(heads));
    EXPECT_EQ(rows[0].error_code, recorded.code);
    EXPECT_EQ(rows[0].error, recorded.message);
    EXPECT_TRUE(rows[0].duration_microseconds.has_value());
    EXPECT_FALSE(rows[0].blob_hash.empty());
    EXPECT_FALSE(rows[0].object_key.empty());

    const ProbeFailure without_sink = failedProbeUpload(payload, [](const PoolPtr &) {});
    const ProbeFailure throwing_sink = failedProbeUpload(
        payload, [](const PoolPtr & pool) { pool->setEventSink([](CasEvent) { throw std::runtime_error("the sink is broken"); }); });
    EXPECT_EQ(without_sink.code, recorded.code);
    EXPECT_EQ(without_sink.message, recorded.message);
    EXPECT_EQ(throwing_sink.code, recorded.code);
    EXPECT_EQ(throwing_sink.message, recorded.message);
}

/// Each case ends with `NETWORK_ERROR` or another code from a `HEAD` that is not a store failure, and
/// each must leave no `BlobProbe` row. Exactly one guard of the failure row decides each case.
TEST(CASPartWriteTxn, BlobProbeWritesNoRowForLocalStops)
{
    const String payload = "probe-local-stop-payload";
    enum class Stop : uint8_t { LocalFault, OtherStoreCode, LostFence, StoppedQuery, BackgroundStop, RefusedBeforeFirstSend };
    const auto network_error = [] { return std::make_exception_ptr(DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "a network error")); };
    for (const Stop stop :
         {Stop::LocalFault, Stop::OtherStoreCode, Stop::LostFence, Stop::StoppedQuery, Stop::BackgroundStop, Stop::RefusedBeforeFirstSend})
    {
        SCOPED_TRACE(static_cast<int>(stop));
        BlobProbeFixture f(payload, /*clock_step_ms=*/10'000);
        auto events = captureEvents(f.pool);
        f.backend->head_fault_count = -1;
        int streams = 0;
        const auto upload = [&] { (void)f.build->putBlob(idOf(payload), countingSource(payload, streams)); };
        int code = 0;
        switch (stop)
        {
            case Stop::LocalFault:
                f.backend->head_fault = std::make_exception_ptr(std::runtime_error("a local fault"));
                code = codeOnQueryThread([&](DB::Cas::tests::CasKillableQuery &) { upload(); });
                EXPECT_EQ(code, -1) << "a non-store exception propagates unchanged";
                break;
            case Stop::OtherStoreCode:
                /// A refusal propagates on the first attempt with its own code, so only the code check can keep the row out.
                f.backend->head_fault = std::make_exception_ptr(DB::Exception(DB::ErrorCodes::READONLY, "a read-only store"));
                expectThrowsCode(DB::ErrorCodes::READONLY, upload);
                EXPECT_EQ(f.backend->blob_head_attempts, 1);
                break;
            case Stop::LostFence:
                f.backend->on_head_fault = [&] { f.pool->tripMountLost(); };
                expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, upload);
                break;
            case Stop::StoppedQuery:
                f.backend->head_fault = network_error();
                code = codeOnQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
                {
                    f.backend->on_head_fault = [&] { query.kill(); };
                    upload();
                });
                EXPECT_EQ(code, DB::ErrorCodes::NETWORK_ERROR) << "the stopped query keeps the store failure, so the catch is reached";
                break;
            case Stop::BackgroundStop:
                f.backend->head_fault = network_error();
                code = codeOnQueryThread([&](DB::Cas::tests::CasKillableQuery &)
                {
                    std::atomic<bool> stopped{false};
                    const auto background = DB::Cas::OwnerScope::background([&]
                    {
                        if (stopped.load())
                            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "background owner stopped");
                    });
                    f.backend->on_head_fault = [&] { stopped = true; };
                    upload();
                });
                EXPECT_EQ(code, DB::ErrorCodes::NETWORK_ERROR) << "the owner's verdict is a network error, so the catch is reached";
                break;
            case Stop::RefusedBeforeFirstSend:
                f.pool->mountRequests().setAttemptReservationForTest(10'000'000'000ULL);
                expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, upload);
                EXPECT_EQ(f.backend->blob_head_attempts, 0);
                break;
        }
        f.pool->setEventSink(nullptr);
        EXPECT_TRUE(events->typed(CasLogEventType::BlobProbe).empty());
    }
}

TEST(CASPartWriteTxn, ManifestWriteRowCarriesAttempts)
{
    for (const int faults : {0, 1})
    {
        SCOPED_TRACE(faults);
        auto b = std::make_shared<ManifestPutFaultBackend>();
        auto s = openPool(b);
        useVirtualMountRequestClock(s);
        auto events = captureEvents(s);
        b->fault_count = faults;
        auto build = startBuildFor(s, RootNamespace{"srv/tbl"}, "part_attempts");
        (void)build->stageManifest({blobManifestEntry("a.bin", "a")});
        s->setEventSink(nullptr);

        const auto rows = events->typed(CasLogEventType::ManifestWrite);
        ASSERT_EQ(rows.size(), 1u);
        EXPECT_EQ(rows[0].attempts, std::optional<UInt64>(1 + faults));
    }
}

namespace
{

/// Loses the response of the next `fault_count` ref-log creates before they land, so the engine sends them again.
class RefLogCreateTimeoutBackend final : public InMemoryBackend
{
public:
    using InMemoryBackend::write;

    int fault_count = 0;

    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value,
                                             TransportAccess & access) override
    {
        if (fault_count > 0 && !expected_value && key.find("/_log/") != String::npos)
        {
            --fault_count;
            throw Poco::TimeoutException("RefLogCreateTimeoutBackend: simulated ambiguous result (response lost)");
        }
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }
};

std::optional<UInt64> onlyAttempts(const DB::Cas::tests::SharedEventLog & events, CasLogEventType type)
{
    const auto rows = events.typed(type);
    EXPECT_EQ(rows.size(), 1u) << static_cast<int>(type);
    return rows.empty() ? std::nullopt : rows[0].attempts;
}

}

TEST(CASPartWriteTxn, RefLogRowsCarryAppendAttempts)
{
    for (const int faults : {0, 1})
    {
        SCOPED_TRACE(faults);
        const std::optional<UInt64> expected = 1 + faults;
        auto b = std::make_shared<RefLogCreateTimeoutBackend>();
        auto s = openPool(b);
        useVirtualMountRequestClock(s);
        const RootNamespace ns{"srv1/events-attempts"};

        auto first = startWiredBuild(s, ns, "all_1_1_0");
        const ManifestId m1 = first->stageManifest({inlineManifestEntry("f", "1")});
        {
            auto events = captureEvents(s);
            b->fault_count = faults;
            first->precommitAdd(ns, "all_1_1_0", m1);
            s->setEventSink(nullptr);
            EXPECT_EQ(onlyAttempts(*events, CasLogEventType::PrecommitAdd), expected);
        }
        {
            auto events = captureEvents(s);
            b->fault_count = faults;
            first->promote(ns, "all_1_1_0", first->buildId(), m1);
            s->setEventSink(nullptr);
            EXPECT_EQ(onlyAttempts(*events, CasLogEventType::RefPublish), expected);
            EXPECT_TRUE(events->typed(CasLogEventType::RefRepoint).empty());
        }

        auto second = startWiredBuild(s, ns, "all_1_1_0");
        const ManifestId m2 = second->stageManifest({inlineManifestEntry("f", "2")});
        second->precommitAdd(ns, "all_1_1_0", m2);
        {
            auto events = captureEvents(s);
            b->fault_count = faults;
            second->promote(ns, "all_1_1_0", second->buildId(), m2, PublishPolicy::replaceIfCurrent(m1.ref));
            s->setEventSink(nullptr);
            EXPECT_EQ(onlyAttempts(*events, CasLogEventType::RefPublish), expected);
            EXPECT_EQ(onlyAttempts(*events, CasLogEventType::RefRepoint), expected) << "one append, one count";
        }

        auto third = startWiredBuild(s, ns, "all_2_2_0");
        third->precommitAdd(ns, "all_2_2_0", third->stageManifest({inlineManifestEntry("f", "3")}));
        {
            auto events = captureEvents(s);
            b->fault_count = faults;
            third->abandon();
            s->setEventSink(nullptr);
            EXPECT_EQ(onlyAttempts(*events, CasLogEventType::PrecommitRemove), expected);
        }
    }
}

/// A precommit that appended nothing leaves nothing to remove: that row reports no request.
TEST(CASPartWriteTxn, SkippedPrecommitRemoveRowHasNoAttempts)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/events-attempts-skip"};
    auto build = startWiredBuild(s, ns, "all_1_1_0");
    const ManifestId id = build->stageManifest({inlineManifestEntry("f", "x")});
    build->precommitAdd(ns, "all_1_1_0", id);
    build->promote(ns, "all_1_1_0", build->buildId(), id);

    auto redrive = startWiredBuild(s, ns, "all_1_1_0");
    redrive->precommitAdd(ns, "all_1_1_0", id);
    auto events = captureEvents(s);
    redrive->abandon();
    s->setEventSink(nullptr);

    const auto removals = events->typed(CasLogEventType::PrecommitRemove);
    ASSERT_EQ(removals.size(), 1u);
    EXPECT_EQ(removals[0].status, CasEventStatus::Skipped);
    EXPECT_EQ(removals[0].reason, CasReasonCode::ObjectAbsent);
    EXPECT_FALSE(removals[0].attempts.has_value());
}

TEST(CASPartWriteEvents, PublishWritesTypedBuildManifestPrecommitAndPublishRows)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    auto events = captureEvents(s);
    const RootNamespace ns{"srv1/events"};
    const String payload = "typed-publish-payload";

    auto build = startWiredBuild(s, ns, "all_1_1_0");
    const String build_hex = u128ToHex(build->buildId());
    const ManifestId id = build->stageManifest({blobManifestEntry("data.bin", payload), inlineManifestEntry("count.txt", "17")});
    build->precommitAdd(ns, "all_1_1_0", id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(ns, "all_1_1_0", build->buildId(), id);
    s->setEventSink(nullptr);

    const auto starts = events->typed(CasLogEventType::BuildStart);
    ASSERT_EQ(starts.size(), 1u);
    EXPECT_EQ(starts[0].status, CasEventStatus::Ok);
    EXPECT_EQ(starts[0].reason, CasReasonCode::None);
    EXPECT_EQ(starts[0].namespace_, ns.string());
    EXPECT_EQ(starts[0].ref_name, "all_1_1_0");
    EXPECT_EQ(starts[0].build_id, build_hex);
    EXPECT_EQ(starts[0].writer_epoch, id.ref.writer_epoch);

    const auto manifests = events->typed(CasLogEventType::ManifestWrite);
    ASSERT_EQ(manifests.size(), 1u);
    const CasEvent & m = manifests[0];
    EXPECT_EQ(m.status, CasEventStatus::Ok);
    EXPECT_EQ(m.reason, CasReasonCode::None);
    EXPECT_EQ(m.namespace_, ns.string());
    EXPECT_EQ(m.manifest_id, manifestRefDebugString(id.ref));
    EXPECT_EQ(m.build_id, build_hex);
    {
        OperationForTest op(*b);
        const auto stored = (*op).head(s->layout().manifestKey(id), Retry::once());
        ASSERT_TRUE(stored.has_value());
        EXPECT_EQ(m.object_version, stored->etag.render());
        EXPECT_EQ(m.stored_bytes, std::optional<UInt64>(stored->size));
    }
    EXPECT_EQ(m.payload_bytes, std::optional<UInt64>(payload.size() + 2));
    EXPECT_EQ(m.files_count, 2u);
    EXPECT_FALSE(m.is_files_truncated);
    std::map<String, CasLogFile> files;
    for (const CasLogFile & file : m.files)
        files.emplace(file.name, file);
    ASSERT_EQ(files.size(), 2u);
    EXPECT_EQ(files.at("data.bin").storage, CasLogFileStorage::Blob);
    EXPECT_EQ(files.at("data.bin").blob_hash, blobIdOf(idOf(payload)));
    EXPECT_EQ(files.at("data.bin").payload_bytes, payload.size());
    EXPECT_EQ(files.at("count.txt").storage, CasLogFileStorage::Inline);
    EXPECT_EQ(files.at("count.txt").blob_hash, "");
    EXPECT_EQ(files.at("count.txt").payload_bytes, 2u);

    const auto precommits = events->typed(CasLogEventType::PrecommitAdd);
    ASSERT_EQ(precommits.size(), 1u);
    EXPECT_EQ(precommits[0].status, CasEventStatus::Ok);
    EXPECT_EQ(precommits[0].namespace_, ns.string());
    EXPECT_EQ(precommits[0].ref_name, "all_1_1_0");
    EXPECT_EQ(precommits[0].manifest_id, manifestRefDebugString(id.ref));
    EXPECT_EQ(precommits[0].build_id, build_hex);
    EXPECT_TRUE(parseRefTxnId(precommits[0].ref_log_id).has_value()) << precommits[0].ref_log_id;

    const auto publishes = events->typed(CasLogEventType::RefPublish);
    ASSERT_EQ(publishes.size(), 1u);
    EXPECT_EQ(publishes[0].status, CasEventStatus::Ok);
    EXPECT_EQ(publishes[0].namespace_, ns.string());
    EXPECT_EQ(publishes[0].ref_name, "all_1_1_0");
    EXPECT_EQ(publishes[0].manifest_id, manifestRefDebugString(id.ref));
    EXPECT_EQ(publishes[0].build_id, build_hex);
    const auto publish_log_id = parseRefTxnId(publishes[0].ref_log_id);
    ASSERT_TRUE(publish_log_id.has_value()) << publishes[0].ref_log_id;
    EXPECT_GT(*publish_log_id, *parseRefTxnId(precommits[0].ref_log_id));

    EXPECT_TRUE(events->typed(CasLogEventType::RefRepoint).empty());
    for (const CasEvent & e : events->snapshot())
    {
        EXPECT_TRUE(DB::Cas::tests::isKnownCasLogTriple(e.event_type, e.status, e.reason))
            << "unknown triple: event_type " << static_cast<int>(e.event_type) << " status " << static_cast<int>(e.status)
            << " reason " << static_cast<int>(e.reason);
    }
}

TEST(CASPartWriteEvents, ManifestFileListStopsAtTheSinkCap)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    s->setEventSink(CasEventSink([events](CasEvent e) { events->push(std::move(e)); }).withMaxFileListEntries(2));
    EXPECT_EQ(s->maxEventFileListEntries(), 2u);
    const RootNamespace ns{"srv1/events-cap"};

    auto build = startWiredBuild(s, ns, "all_1_1_0");
    build->stageManifest({blobManifestEntry("a.bin", "aa"), blobManifestEntry("b.bin", "bbb"),
                          blobManifestEntry("c.bin", "cccc"), inlineManifestEntry("d.txt", "d")});
    s->setEventSink(nullptr);

    const auto manifests = events->typed(CasLogEventType::ManifestWrite);
    ASSERT_EQ(manifests.size(), 1u);
    const CasEvent & m = manifests[0];
    EXPECT_EQ(m.files_count, 4u) << "the count is complete";
    EXPECT_EQ(m.files.size(), 2u);
    EXPECT_TRUE(m.is_files_truncated);
    EXPECT_EQ(m.payload_bytes, std::optional<UInt64>(2 + 3 + 4 + 1)) << "the sum is complete";
}

TEST(CASPartWriteEvents, RepublishOfTheCommittedManifestWritesNoRow)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/events-noop"};
    auto build = startWiredBuild(s, ns, "all_1_1_0");
    const ManifestId id = build->stageManifest({inlineManifestEntry("f", "x")});
    build->precommitAdd(ns, "all_1_1_0", id);
    build->promote(ns, "all_1_1_0", build->buildId(), id);

    auto events = captureEvents(s);
    auto redrive = startWiredBuild(s, ns, "all_1_1_0");
    redrive->precommitAdd(ns, "all_1_1_0", id);
    EXPECT_FALSE(redrive->promote(ns, "all_1_1_0", redrive->buildId(), id));
    s->setEventSink(nullptr);

    EXPECT_EQ(rowsOf(*events, CasLogEventType::PrecommitAdd), 0u) << "nothing was appended";
    EXPECT_EQ(rowsOf(*events, CasLogEventType::RefPublish), 0u) << "nothing was appended";
    EXPECT_EQ(events->typed(CasLogEventType::BuildStart).size(), 1u);
}

TEST(CASPartWriteEvents, RepointWritesPublishAndRepointRowsOfOneRecord)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/events-repoint"};
    auto first = startWiredBuild(s, ns, "all_1_1_0");
    const ManifestId m1 = first->stageManifest({inlineManifestEntry("f", "1")});
    first->precommitAdd(ns, "all_1_1_0", m1);
    first->promote(ns, "all_1_1_0", first->buildId(), m1);

    auto events = captureEvents(s);
    auto second = startWiredBuild(s, ns, "all_1_1_0");
    const ManifestId m2 = second->stageManifest({inlineManifestEntry("f", "2")});
    second->precommitAdd(ns, "all_1_1_0", m2);
    second->promote(ns, "all_1_1_0", second->buildId(), m2, PublishPolicy::replaceIfCurrent(m1.ref));
    s->setEventSink(nullptr);

    const auto publishes = events->typed(CasLogEventType::RefPublish);
    const auto repoints = events->typed(CasLogEventType::RefRepoint);
    ASSERT_EQ(publishes.size(), 1u);
    ASSERT_EQ(repoints.size(), 1u);
    EXPECT_EQ(repoints[0].status, CasEventStatus::Ok);
    EXPECT_EQ(repoints[0].reason, CasReasonCode::None);
    EXPECT_EQ(repoints[0].namespace_, ns.string());
    EXPECT_EQ(repoints[0].ref_name, "all_1_1_0");
    EXPECT_EQ(repoints[0].manifest_id, manifestRefDebugString(m2.ref));
    EXPECT_EQ(repoints[0].old_manifest_id, manifestRefDebugString(m1.ref));
    EXPECT_EQ(repoints[0].build_id, u128ToHex(second->buildId()));
    EXPECT_FALSE(repoints[0].ref_log_id.empty());
    EXPECT_EQ(repoints[0].ref_log_id, publishes[0].ref_log_id);
}

TEST(CASPartWriteEvents, AbandonWritesPrecommitRemoveAndBuildAbortRows)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/events-abandon"};
    auto build = startWiredBuild(s, ns, "all_1_1_0");
    const ManifestId id = build->stageManifest({inlineManifestEntry("f", "x")});
    build->precommitAdd(ns, "all_1_1_0", id);

    auto events = captureEvents(s);
    build->abandon();
    s->setEventSink(nullptr);

    const auto removals = events->typed(CasLogEventType::PrecommitRemove);
    ASSERT_EQ(removals.size(), 1u);
    EXPECT_EQ(removals[0].status, CasEventStatus::Ok);
    EXPECT_EQ(removals[0].reason, CasReasonCode::None);
    EXPECT_EQ(removals[0].namespace_, ns.string());
    EXPECT_EQ(removals[0].ref_name, "all_1_1_0");
    EXPECT_EQ(removals[0].manifest_id, manifestRefDebugString(id.ref));
    EXPECT_EQ(removals[0].writer_epoch, id.ref.writer_epoch);
    EXPECT_EQ(removals[0].build_id, u128ToHex(build->buildId()));
    EXPECT_TRUE(parseRefTxnId(removals[0].ref_log_id).has_value()) << removals[0].ref_log_id;

    const auto aborts = events->typed(CasLogEventType::BuildAbort);
    ASSERT_EQ(aborts.size(), 1u);
    EXPECT_EQ(aborts[0].status, CasEventStatus::Ok);
    EXPECT_EQ(aborts[0].reason, CasReasonCode::None);
    EXPECT_EQ(aborts[0].build_id, u128ToHex(build->buildId()));
}

TEST(CASPartWriteEvents, NamespaceRemovalAbortIsCodedNamespaceRemoved)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    const RootNamespace ns{"srv1/events-drop"};
    auto build = startWiredBuild(s, ns, "all_1_1_0");
    const ManifestId id = build->stageManifest({inlineManifestEntry("f", "x")});
    build->precommitAdd(ns, "all_1_1_0", id);
    s->dropNamespace(ns);

    auto events = captureEvents(s);
    build->abandon();
    s->setEventSink(nullptr);

    const auto aborts = events->typed(CasLogEventType::BuildAbort);
    ASSERT_EQ(aborts.size(), 1u);
    EXPECT_EQ(aborts[0].status, CasEventStatus::Ok);
    EXPECT_EQ(aborts[0].reason, CasReasonCode::NamespaceRemoved);
    EXPECT_EQ(aborts[0].namespace_, ns.string());
    EXPECT_EQ(aborts[0].build_id, u128ToHex(build->buildId()));
    EXPECT_TRUE(events->typed(CasLogEventType::PrecommitRemove).empty());
}

TEST(CASPartWriteEvents, TrustedReuseRowFollowsTheAppendedPublish)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    {
        const RootNamespace seed_ns{"srv1/trusted-seed"};
        auto seed = startBuildFor(s, seed_ns, "part");
        const ManifestId seed_manifest = durablyPrecommit(seed, seed_ns, "part", {blobManifestEntryStreaming("data.bin", "payload-TE")});
        seed->putBlob(streamRefOf("payload-TE"), BlobSource::fromString("payload-TE"));
        seed->promote(seed_ns, "part", seed->buildId(), seed_manifest);
    }
    const RootNamespace ns{"srv1/trusted-events"};
    {
        auto occupant = startWiredBuild(s, ns, "part_1");
        const ManifestId other = durablyPrecommit(occupant, ns, "part_1", {inlineManifestEntry("g", "y")});
        occupant->promote(ns, "part_1", occupant->buildId(), other);
    }
    auto build = startWiredBuild(s, ns, "part_1");
    const ManifestEntry entry = blobManifestEntryStreaming("data.bin", "payload-TE");
    build->adoptEvidence(entry);
    const ManifestId id = durablyPrecommit(build, ns, "part_1", {entry});

    /// The builder passes the trusted leaf, then refuses the occupied destination: nothing is appended.
    auto events = captureEvents(s);
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { build->promote(ns, "part_1", build->buildId(), id); });
    s->setEventSink(nullptr);
    EXPECT_EQ(rowsOf(*events, CasLogEventType::BlobReuse), 0u)
        << "a reuse row was written for a promote that appended nothing";
}

TEST(CASPartWriteEvents, TrustedReuseRowIsCodedReferencedByManifest)
{
    auto b = std::make_shared<InMemoryBackend>();
    auto s = openPool(b);
    {
        const RootNamespace seed_ns{"srv1/trusted-seed"};
        auto seed = startBuildFor(s, seed_ns, "part");
        const ManifestId seed_manifest = durablyPrecommit(seed, seed_ns, "part", {blobManifestEntryStreaming("data.bin", "payload-TR2")});
        seed->putBlob(streamRefOf("payload-TR2"), BlobSource::fromString("payload-TR2"));
        seed->promote(seed_ns, "part", seed->buildId(), seed_manifest);
    }
    const RootNamespace ns{"srv1/trusted-events"};
    auto build = startWiredBuild(s, ns, "part_1");
    const ManifestEntry entry = blobManifestEntryStreaming("data.bin", "payload-TR2");
    build->adoptEvidence(entry);
    const ManifestId id = durablyPrecommit(build, ns, "part_1", {entry});

    auto events = captureEvents(s);
    build->promote(ns, "part_1", build->buildId(), id);
    s->setEventSink(nullptr);

    const auto reuses = events->typed(CasLogEventType::BlobReuse);
    ASSERT_EQ(reuses.size(), 1u);
    EXPECT_EQ(reuses[0].status, CasEventStatus::Ok);
    EXPECT_EQ(reuses[0].reason, CasReasonCode::BlobReferencedByManifest);
    EXPECT_EQ(reuses[0].blob_hash, blobIdOf(entry.ref));
    EXPECT_EQ(reuses[0].payload_bytes, std::optional<UInt64>(entry.blob_size));
    EXPECT_FALSE(reuses[0].stored_bytes.has_value()) << "no request was made";
    EXPECT_TRUE(reuses[0].object_version.empty()) << "no request was made";
    EXPECT_FALSE(reuses[0].attempts.has_value()) << "no request was made";
    EXPECT_EQ(reuses[0].build_id, u128ToHex(build->buildId()));
}
