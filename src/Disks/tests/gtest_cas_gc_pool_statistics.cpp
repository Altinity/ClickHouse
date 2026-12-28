#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestBudget.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestMetrics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/CasDiskMetrics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldStatsFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRecordStreamFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseNames.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcScheduler.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcShardPlan.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcStatistics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include "cas_sweep_test_support.h"
#include "cas_test_helpers.h"
#include "cas_time_taking_backend.h"

#include <base/hex.h>

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <ostream>
#include <random>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace DB::Cas
{
/// Readable failures: a `PoolPayloadSums` prints its eight figures, `-` for an unknown one.
static void PrintTo(const PoolPayloadSums & sums, std::ostream * out)
{
    const auto text = [](const std::optional<uint64_t> & figure) { return figure ? std::to_string(*figure) : String("-"); };
    *out << "{blobs " << text(sums.blobs_referenced) << ", refs " << text(sums.blob_references)
         << ", blob_bytes " << text(sums.blobs_referenced_payload_bytes) << ", ref_bytes " << text(sums.blob_references_payload_bytes)
         << ", manifests " << text(sums.manifests_owned) << ", stored " << text(sums.manifests_owned_stored_bytes)
         << ", inline_files " << text(sums.inline_files) << ", inline_bytes " << text(sums.inline_payload_bytes) << "}";
}
}

namespace DB::ErrorCodes
{
extern const int ABORTED;
extern const int CORRUPTED_DATA;
extern const int MEMORY_LIMIT_EXCEEDED;
extern const int UNKNOWN_FORMAT_VERSION;
}

namespace
{

const UInt128 kGc = hexToU128("00000000000000000000000000000001");

ManifestRef ref(uint64_t seq, uint64_t inst)
{
    return ManifestRef{.writer_epoch = 1, .build_sequence = seq, .manifest_ordinal = static_cast<uint32_t>(inst)};
}

std::map<String, String> objectsUnder(Backend & backend, const String & prefix)
{
    OperationForTest op(backend);
    std::map<String, String> objects;
    String cursor;
    while (true)
    {
        const ListPage page = (*op).list(prefix, cursor, 1000, Retry::standard());
        for (const ListedKey & listed : page.keys)
            if (const auto got = (*op).read(listed.key, Retry::standard()))
                objects.emplace(listed.key, got->bytes);
        if (page.next_cursor.empty())
            break;
        cursor = page.next_cursor;
    }
    return objects;
}

/// One checksum over the GC state, the generation objects other than `fold_stats` and the ref objects.
String gcObjectsChecksum(Backend & backend, const Layout & layout)
{
    std::map<String, String> objects = objectsUnder(backend, "p/gc/gen/");
    std::erase_if(objects, [](const auto & item) { return item.first.contains("/fold_stats"); });
    /// The goldens pin every seal byte except the payload sums, which the sums tests check.
    for (auto & [key, bytes] : objects)
        if (key.ends_with("/fold_seal"))
        {
            CasFoldSeal seal = decodeFoldSeal(bytes);
            seal.payload_sums = PoolPayloadSums{};
            bytes = encodeFoldSeal(seal);
        }
    objects.merge(objectsUnder(backend, "p/cas/ns/"));
    {
        OperationForTest op(backend);
        if (const auto got = (*op).read(layout.gcStateKey(), Retry::standard()))
            objects.emplace(layout.gcStateKey(), got->bytes);
    }
    String all;
    for (const auto & [key, bytes] : objects)
        all += key + '\0' + std::to_string(bytes.size()) + '\0' + bytes;
    return getHexUIntLowercase(sourceEdgeRunChecksum(all)) + " " + std::to_string(objects.size());
}

}

namespace
{

/// The checksums, after each round, of a scripted pool folded round by round. `blob_hash` names blob `n`.
/// `shard_one_runs`, when given, receives the number of run objects of GC shard 1 left at the end.
std::vector<String> scriptedPoolChecksums(const std::function<DB::UInt128(uint64_t)> & blob_hash, size_t * shard_one_runs = nullptr)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p", .server_root_id = "test", .gc_shards = 2, .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    const RootNamespace ns_a{"00/aa@cas@"};
    const RootNamespace ns_b{"00/bb@cas@"};

    for (uint64_t blob = 1; blob <= 8; ++blob)
        writeBlobBody(*backend, layout, blob_hash(blob));
    writeManifestRaw(*backend, layout, ns_a, ref(1, 1),
        {blobEntryFor("a", blob_hash(1)), blobEntryFor("b", blob_hash(1)), blobEntryFor("c", blob_hash(2)),
         blobEntryFor("d", blob_hash(3))});
    writeManifestRaw(*backend, layout, ns_b, ref(2, 1), {blobEntryFor("a", blob_hash(3)), blobEntryFor("b", blob_hash(4))});
    writeManifestRaw(*backend, layout, ns_a, ref(3, 1), {blobEntryFor("a", blob_hash(5)), blobEntryFor("b", blob_hash(6))});
    writeManifestRaw(*backend, layout, ns_b, ref(4, 1), {blobEntryFor("a", blob_hash(7))});

    Gc gc(store, kGc, [] { return uint64_t{1'000'000}; }, [] { return uint64_t{5'000}; });
    std::vector<String> checksums;
    const auto round = [&]
    {
        EXPECT_TRUE(runRegularRoundReclaiming(gc).acquired_lease);
        checksums.push_back(gcObjectsChecksum(*backend, layout));
    };

    publishCommittedTransition(*backend, layout, ns_a, "t1", std::nullopt, ref(1, 1));
    publishCommittedTransition(*backend, layout, ns_b, "t2", std::nullopt, ref(2, 1));
    round();
    publishCommittedTransition(*backend, layout, ns_a, "t3", std::nullopt, ref(3, 1));
    round();
    dropRefTransition(*backend, layout, ns_a, "t1", ref(1, 1));
    round();
    round();
    publishCommittedTransition(*backend, layout, ns_b, "t4", std::nullopt, ref(4, 1));
    dropRefTransition(*backend, layout, ns_a, "t3", ref(3, 1));
    round();
    round();
    round();

    EXPECT_TRUE(blobAbsent(*backend, layout, blob_hash(2)));
    EXPECT_TRUE(blobAbsent(*backend, layout, blob_hash(6)));
    EXPECT_FALSE(blobAbsent(*backend, layout, blob_hash(3)));
    EXPECT_FALSE(blobAbsent(*backend, layout, blob_hash(7)));
    if (shard_one_runs)
    {
        *shard_one_runs = 0;
        for (const auto & [key, bytes] : objectsUnder(*backend, "p/gc/gen/"))
            *shard_one_runs += key.contains("/blob_target/1/");
    }
    return checksums;
}

/// Blob `n` keyed by `n` alone: every blob falls into GC shard 0.
DB::UInt128 blobInShardZero(uint64_t n)
{
    return DB::UInt128(n);
}

/// Blob `n` keyed by `n` in the high 64 bits: the shard is `n % gc_shards`, so both shards of the pool hold blobs.
DB::UInt128 blobInShardByParity(uint64_t n)
{
    return (DB::UInt128(n) << 64) | DB::UInt128(n);
}

}

/// The runs, the seals, the outcome logs, `gc/state` and the ref objects of a scripted pool, folded round by round,
/// against checksums recorded before GC wrote a statistics object.
TEST(CASGCPoolStatisticsGolden, RoundObjectsAreByteIdentical)
{
    const std::vector<String> golden = {
        "b9c83c7d6d065b9c81e163b9cf7bd425 7",
        "c0e0d3122f8e860c059fd2bd6b3d7ba4 10",
        "b81849286e3f101409e3c40261543c2a 13",
        "634436d60cb5376e9b5033c8d057e56b 14",
        "3243c05f5a2420e0f291f05b61f6e20f 16",
        "4dfe13f6bddba94d488c0b209848e402 17",
        "e1dfea7b4be28e2da0ad21e89b10bf6a 16",
    };
    EXPECT_EQ(scriptedPoolChecksums(blobInShardZero), golden);
}

/// The same script with blobs in both GC shards, so the runs of shard 1 are pinned too.
TEST(CASGCPoolStatisticsGolden, RoundObjectsAreByteIdenticalOnTwoShards)
{
    const std::vector<String> golden = {
        "dd011795cf0ec778ad695b9b3ab15bdc 8",
        "2f3addeb1b4f2499cd0694fd98c7dec2 12",
        "b50d2af968efc05cd0eb4fd9eb841d7c 16",
        "c710b827c7d9b2f2f29bb803465aef27 18",
        "bfb587d77677d0d082efa7058359d22c 20",
        "b7c2e4d106468e242656f73fdaa07a42 22",
        "bd8c1a8621f7f96ae07f3615edef8044 20",
    };
    size_t shard_one_runs = 0;
    EXPECT_EQ(scriptedPoolChecksums(blobInShardByParity, &shard_one_runs), golden);
    EXPECT_GT(shard_one_runs, 0u);
}

namespace
{

const UInt128 kGcA = hexToU128("0000000000000000000000000000000a");
const UInt128 kGcB = hexToU128("0000000000000000000000000000000b");
const RootNamespace kNsA{"00/aa@cas@"};
const RootNamespace kNsB{"00/bb@cas@"};
constexpr uint64_t kShards = 2;

/// Blob number `n` has a digest whose high 64 bits are `n`, so its GC shard is `n % kShards`.
DB::UInt128 hashOf(uint64_t n)
{
    return (DB::UInt128(n) << 64) | DB::UInt128(n);
}

BlobRef blobOf(uint64_t n)
{
    return BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(hashOf(n))};
}

uint64_t shardOf(uint64_t n)
{
    return blobShard(blobOf(n), kShards);
}

/// The first `count` blob numbers from 1 up that land in `shard`.
std::vector<uint64_t> blobsInShard(uint64_t shard, size_t count, uint64_t from = 1)
{
    std::vector<uint64_t> out;
    for (uint64_t n = from; out.size() < count; ++n)
        if (shardOf(n) == shard)
            out.push_back(n);
    return out;
}

PoolPtr openStatsPool(const std::shared_ptr<InMemoryBackend> & backend, const String & server_root_id = "test",
                      uint64_t max_defer_rounds = 0, uint64_t intent_create_budget = 0, uint64_t gc_shards = kShards)
{
    return Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = server_root_id, .gc_shards = gc_shards,
        .gc_round_intent_create_budget = intent_create_budget, .gc_fold_max_defer_rounds = max_defer_rounds});
}

GcState stateOf(Backend & backend, const Layout & layout)
{
    OperationForTest op(backend);
    return decodeGcState((*op).read(layout.gcStateKey(), Retry::standard())->bytes);
}

AdoptedFold adoptedOf(Backend & backend, const Layout & layout)
{
    const GcState state = stateOf(backend, layout);
    return AdoptedFold{.generation = state.snap_generation, .attempt = state.snap_attempt};
}

String statsKeyOf(const Layout & layout, AdoptedFold fold)
{
    return layout.foldStatsKey(fold.generation, fold.attempt);
}

std::optional<String> bytesAt(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    if (const auto got = (*op).read(key, Retry::standard()))
        return got->bytes;
    return std::nullopt;
}

std::optional<FoldStats> statsAt(Backend & backend, const Layout & layout, AdoptedFold fold)
{
    const auto bytes = bytesAt(backend, statsKeyOf(layout, fold));
    if (!bytes)
        return std::nullopt;
    return decodeFoldStats(openObject(FormatId::FoldStats, *bytes));
}

FoldStats adoptedStats(Backend & backend, const Layout & layout)
{
    const auto stats = statsAt(backend, layout, adoptedOf(backend, layout));
    if (!stats)
        throw std::runtime_error("the adopted fold has no statistics object");
    return *stats;
}

void putRaw(Backend & backend, const String & key, const String & bytes)
{
    OperationForTest op(backend);
    if ((*op).head(key, Retry::standard()))
        ASSERT_EQ((*op).removeCurrent(key, Retry::standard()), Removal::Removed);
    ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(key, bytes, Retry::standard())));
}

void removeKey(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    ASSERT_EQ((*op).removeCurrent(key, Retry::standard()), Removal::Removed);
}

uint64_t storedSize(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    return (*op).head(key, Retry::standard())->size;
}

/// Every key under the generation prefixes.
std::vector<String> generationKeys(Backend & backend)
{
    std::vector<String> keys;
    for (const auto & [key, bytes] : objectsUnder(backend, "p/gc/gen/"))
        keys.push_back(key);
    return keys;
}

size_t statsObjectCount(Backend & backend)
{
    const std::vector<String> keys = generationKeys(backend);
    return std::count_if(keys.begin(), keys.end(), [](const String & key) { return key.ends_with("/fold_stats.zst"); });
}

/// The ref log objects the next round lists, counted by the test.
uint64_t refLogObjects(Backend & backend, const Layout & layout)
{
    uint64_t logs = 0;
    for (const auto & [key, bytes] : objectsUnder(backend, layout.namespaceStreamRootPrefix()))
        if (const auto parsed = layout.parseRefObjectKey(key); parsed && parsed->kind == RefObjectKind::Log)
            ++logs;
    return logs;
}

/// A manifest of the scenario: its namespace, table, ref and blob numbers (a blob may repeat).
struct TestManifest
{
    RootNamespace ns;
    String table;
    ManifestRef manifest_ref;
    std::vector<uint64_t> blobs;
};

/// A pool scripted by the test, which keeps its own count of what is referenced.
struct Scenario
{
    std::shared_ptr<CountingBackend> backend = std::make_shared<CountingBackend>();
    PoolPtr store;
    uint64_t next_sequence = 1;
    std::map<String, TestManifest> live;
    std::set<uint64_t> written_blobs;
    /// Manifests with an owner, precommit or committed, by build sequence.
    std::map<uint64_t, std::pair<RootNamespace, ManifestRef>> owned;

    /// What the test wrote into a manifest body, kept so a recount needs no decoder.
    struct WrittenManifest
    {
        std::vector<uint64_t> blobs;
        std::vector<String> inline_files;
        uint64_t stored_bytes = 0;
    };
    std::map<uint64_t, WrittenManifest> written;

    explicit Scenario(uint64_t max_defer_rounds = 0, uint64_t intent_create_budget = 0,
                      std::shared_ptr<CountingBackend> backend_ = std::make_shared<CountingBackend>(),
                      uint64_t gc_shards = kShards)
        : backend(std::move(backend_))
        , store(openStatsPool(backend, "test", max_defer_rounds, intent_create_budget, gc_shards))
    {
    }

    const Layout & layout() const { return store->layout(); }

    void publish(const RootNamespace & ns, const String & table, std::vector<uint64_t> blobs)
    {
        std::vector<ManifestEntry> entries;
        for (size_t i = 0; i < blobs.size(); ++i)
        {
            if (written_blobs.insert(blobs[i]).second)
                writeBlobBody(*backend, layout(), hashOf(blobs[i]));
            entries.push_back(blobEntryFor("f" + std::to_string(i), hashOf(blobs[i])));
        }
        const ManifestRef manifest_ref = ref(next_sequence++, 1);
        writeManifestRaw(*backend, layout(), ns, manifest_ref, entries);
        publishCommittedTransition(*backend, layout(), ns, table, std::nullopt, manifest_ref);
        live[table] = TestManifest{.ns = ns, .table = table, .manifest_ref = manifest_ref, .blobs = std::move(blobs)};
        owned[manifest_ref.build_sequence] = {ns, manifest_ref};
    }

    void drop(const String & table)
    {
        const TestManifest dropped = live.at(table);
        dropRefTransition(*backend, layout(), dropped.ns, table, dropped.manifest_ref);
        live.erase(table);
        owned.erase(dropped.manifest_ref.build_sequence);
    }

    static constexpr uint64_t kBlobSizeBase = 1000;

    /// Writes the body of a new manifest: blob `n` has size `kBlobSizeBase + n`, one `Inline` entry per string.
    ManifestRef writeSized(const RootNamespace & ns, const std::vector<uint64_t> & blobs, const std::vector<String> & inline_files,
                           std::optional<ManifestRef> at = std::nullopt)
    {
        std::vector<ManifestEntry> entries;
        for (size_t i = 0; i < blobs.size(); ++i)
        {
            if (written_blobs.insert(blobs[i]).second)
                writeBlobBody(*backend, layout(), hashOf(blobs[i]));
            entries.push_back(blobEntryFor(fmt::format("f{:02}", i), hashOf(blobs[i]), kBlobSizeBase + blobs[i]));
        }
        for (size_t i = 0; i < inline_files.size(); ++i)
        {
            ManifestEntry entry;
            entry.path = fmt::format("i{:02}", i);
            entry.placement = EntryPlacement::Inline;
            entry.inline_bytes = inline_files[i];
            entries.push_back(std::move(entry));
        }
        const ManifestRef manifest_ref = at ? *at : ref(next_sequence++, 1);
        writeManifestRaw(*backend, layout(), ns, manifest_ref, entries);
        written[manifest_ref.build_sequence] = WrittenManifest{
            .blobs = blobs, .inline_files = inline_files,
            .stored_bytes = storedSize(*backend, layout().manifestKey(ManifestId{ns, manifest_ref}))};
        return manifest_ref;
    }

    void publishSized(const RootNamespace & ns, const String & table, std::vector<uint64_t> blobs, const std::vector<String> & inline_files)
    {
        const ManifestRef manifest_ref = writeSized(ns, blobs, inline_files);
        publishCommittedTransition(*backend, layout(), ns, table, std::nullopt, manifest_ref);
        live[table] = TestManifest{.ns = ns, .table = table, .manifest_ref = manifest_ref, .blobs = std::move(blobs)};
        owned[manifest_ref.build_sequence] = {ns, manifest_ref};
    }

    ManifestRef addPrecommit(const RootNamespace & ns, const String & table, const std::vector<uint64_t> & blobs,
                             const std::vector<String> & inline_files)
    {
        const ManifestRef manifest_ref = writeSized(ns, blobs, inline_files);
        addPrecommitTransition(*backend, layout(), ns, UInt128(0), table, std::nullopt, manifest_ref);
        owned[manifest_ref.build_sequence] = {ns, manifest_ref};
        return manifest_ref;
    }

    void promote(const RootNamespace & ns, const String & table, const ManifestRef & manifest_ref)
    {
        promoteTransition(*backend, layout(), ns, UInt128(0), table, manifest_ref);
    }

    /// The committed binding `from` becomes `to` at the same manifest.
    void moveCommitted(const RootNamespace & ns, const String & from, const String & to, const ManifestRef & manifest_ref)
    {
        const uint64_t sequence = appendRefLogSeed(*backend, layout(), ns,
            {ownerTransitionOp(RefOwnerBinding{RefOwnerKind::Committed, from, manifest_ref},
                               RefOwnerBinding{RefOwnerKind::Committed, to, manifest_ref})});
        publishRecoverableCkptForSemanticWrapper(*backend, layout(), ns, RefTxnId{1, sequence});
    }

    void removePrecommit(const RootNamespace & ns, const String & table, const ManifestRef & manifest_ref)
    {
        const uint64_t sequence = appendRefLogSeed(*backend, layout(), ns,
            {ownerTransitionOp(RefOwnerBinding{RefOwnerKind::Precommit, table, manifest_ref}, std::nullopt)});
        publishRecoverableCkptForSemanticWrapper(*backend, layout(), ns, RefTxnId{1, sequence});
        owned.erase(manifest_ref.build_sequence);
    }

    /// The eight figures computed from scratch: each owned manifest is read back, its stored size taken and its body decoded.
    PoolPayloadSums oracle() const
    {
        ManifestFigures manifests;
        uint64_t references = 0;
        uint64_t reference_bytes = 0;
        std::map<String, uint64_t> distinct;
        OperationForTest op(*backend);
        for (const auto & [sequence, owner] : owned)
        {
            const auto got = (*op).read(layout().manifestKey(ManifestId{owner.first, owner.second}), Retry::standard());
            if (!got)
                throw std::runtime_error("an owned manifest has no body");
            const PartManifest body = decodePartManifest(openObject(FormatId::PartManifest, got->bytes));
            ++manifests.manifests;
            manifests.stored_bytes += got->bytes.size();
            for (const ManifestEntry & entry : body.entries)
            {
                if (entry.placement == EntryPlacement::Inline)
                {
                    ++manifests.inline_files;
                    manifests.inline_bytes += entry.inline_bytes.size();
                }
                if (entry.placement == EntryPlacement::Blob)
                {
                    ++references;
                    reference_bytes += entry.blob_size;
                    distinct[layout().blobKey(entry.ref)] = entry.blob_size;
                }
            }
        }
        uint64_t distinct_bytes = 0;
        for (const auto & [key, size] : distinct)
            distinct_bytes += size;
        PoolPayloadSums sums;
        sums.blobs_referenced = distinct.size();
        sums.blob_references = references;
        sums.blobs_referenced_payload_bytes = distinct_bytes;
        sums.blob_references_payload_bytes = reference_bytes;
        sums.manifests_owned = manifests.manifests;
        sums.manifests_owned_stored_bytes = manifests.stored_bytes;
        sums.inline_files = manifests.inline_files;
        sums.inline_payload_bytes = manifests.inline_bytes;
        return sums;
    }

    /// The eight figures from what the test itself wrote, with no decoder and no production helper.
    PoolPayloadSums modelOracle() const
    {
        uint64_t manifests = 0;
        uint64_t stored = 0;
        uint64_t inline_files = 0;
        uint64_t inline_bytes = 0;
        uint64_t references = 0;
        uint64_t reference_bytes = 0;
        std::set<uint64_t> distinct;
        for (const auto & [sequence, owner] : owned)
        {
            const WrittenManifest & manifest = written.at(sequence);
            ++manifests;
            stored += manifest.stored_bytes;
            for (const String & file : manifest.inline_files)
            {
                ++inline_files;
                inline_bytes += file.size();
            }
            for (const uint64_t blob : manifest.blobs)
            {
                ++references;
                reference_bytes += kBlobSizeBase + blob;
                distinct.insert(blob);
            }
        }
        uint64_t distinct_bytes = 0;
        for (const uint64_t blob : distinct)
            distinct_bytes += kBlobSizeBase + blob;
        return PoolPayloadSums{
            .blobs_referenced = distinct.size(), .blob_references = references,
            .blobs_referenced_payload_bytes = distinct_bytes, .blob_references_payload_bytes = reference_bytes,
            .manifests_owned = manifests, .manifests_owned_stored_bytes = stored,
            .inline_files = inline_files, .inline_payload_bytes = inline_bytes};
    }

    /// The drop of the namespace `ns` as the pool records it, with `round` as the stamp, and without the
    /// cleanup that follows. `Live -> Removing` in the catalog.
    void startRemoving(const RootNamespace & ns, uint64_t round)
    {
        CasRequests requests = openRequestsForTest(backend);
        CasOperation op = requests.admit();
        const CasRefCatalog::Snapshot catalog = CasRefCatalog::read(op, layout());
        const auto row = std::find_if(catalog.catalog.entries.begin(), catalog.catalog.entries.end(),
            [&](const CatalogEntry & entry) { return entry.ns == ns; });
        ASSERT_NE(row, catalog.catalog.entries.end());
        ASSERT_EQ(CasRefCatalog::beginRemoving(op, layout(), *row, round), CasRefCatalog::BeginRemovingOutcome::Transitioned);
    }

    /// The row of `ns` is gone from the catalog, as after the cleanup. The catalog object is rewritten without it, since
    /// the pool's own paths delete a row only on proof that the cleanup finished.
    void eraseFromCatalog(const RootNamespace & ns)
    {
        CasRequests requests = openRequestsForTest(backend);
        CasOperation op = requests.admit();
        const CasRefCatalog::Snapshot before = CasRefCatalog::read(op, layout());
        RefCatalog next = before.catalog;
        std::erase_if(next.entries, [&](const CatalogEntry & entry) { return entry.ns == ns; });
        ASSERT_TRUE(before.etag.has_value());
        ASSERT_TRUE(std::holds_alternative<Committed>(
            op.replace(layout().refCatalogKey(), encodeRefCatalog(next), *before.etag, Retry::standard())));
    }

    /// Referenced blobs and references (one per file of a live manifest), in `shard` or in all shards.
    std::pair<uint64_t, uint64_t> referenced(std::optional<uint64_t> shard = std::nullopt) const
    {
        std::set<uint64_t> blobs;
        uint64_t references = 0;
        for (const auto & [table, manifest] : live)
            for (const uint64_t blob : manifest.blobs)
                if (!shard || shardOf(blob) == *shard)
                {
                    ++references;
                    blobs.insert(blob);
                }
        return {blobs.size(), references};
    }
};

/// The reducer counts of `stats` match the test's own count, per shard and in total.
void expectReferencedAsCounted(const FoldStats & stats, const Scenario & scenario)
{
    ASSERT_EQ(stats.shards.size(), kShards);
    for (uint64_t shard = 0; shard < kShards; ++shard)
    {
        const auto [blobs, references] = scenario.referenced(shard);
        EXPECT_EQ(stats.shards[shard].blobs_referenced, std::optional<uint64_t>(blobs)) << "shard " << shard;
        EXPECT_EQ(stats.shards[shard].blob_references, std::optional<uint64_t>(references)) << "shard " << shard;
    }
    const auto [blobs, references] = scenario.referenced();
    EXPECT_EQ(stats.head.blobs_referenced, std::optional<uint64_t>(blobs));
    EXPECT_EQ(stats.head.blob_references, std::optional<uint64_t>(references));
}

/// The phase rows of `WritePoolStatistics` a `Gc` emits.
struct StatisticsPhaseRows
{
    std::vector<std::map<String, UInt64>> rows;

    GcPhaseSink sink()
    {
        return [this](const GcPhaseRecord & record)
        {
            if (record.phase == gcPhaseName(GcPhase::WritePoolStatistics))
                rows.push_back(record.metrics);
        };
    }
    const std::map<String, UInt64> & last() const { return rows.back(); }
};

/// `fold` as a follower on `gc`'s server sees it now.
AdoptedFoldSighting sightingOf(const Gc & gc, AdoptedFold fold)
{
    return AdoptedFoldSighting{.fold = fold, .statistics_revision = gc.poolStatistics().revision()};
}

RoundReport foldRound(Gc & gc)
{
    RoundReport report = runRegularRoundReclaiming(gc);
    EXPECT_TRUE(report.acquired_lease);
    EXPECT_FALSE(report.deferred);
    return report;
}

/// The round of `gc` that steals the lease, after a round of `gc` observed the incumbent and the incumbent stayed idle.
void stealLease(Gc & gc)
{
    const RoundReport report = runRegularRoundReclaiming(gc);
    EXPECT_TRUE(report.acquired_lease);
    EXPECT_FALSE(report.deferred);
}

}

/// After each fold every tier A value and the reducer counts equal counts the test makes itself.
TEST(CASGCPoolStatistics, ValuesEqualTheTestsOwnCounts)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 3);
    const std::vector<uint64_t> one = blobsInShard(1, 3);
    s.publish(kNsA, "t1", {zero[0], zero[0], zero[1], one[0]});
    s.publish(kNsB, "t2", {one[0], one[1]});
    Gc gc(s.store, kGc);
    StatisticsPhaseRows phases;
    gc.setPhaseSink(phases.sink());

    const uint64_t logs_before_first = refLogObjects(*s.backend, s.layout());
    ASSERT_TRUE(gc.poolStatistics().head() == std::nullopt);
    foldRound(gc);
    const AdoptedFold first = adoptedOf(*s.backend, s.layout());
    const FoldStats stats = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(stats.head.generation, first.generation);
    EXPECT_EQ(stats.head.attempt, first.attempt);
    EXPECT_EQ(stats.head.seal_checksum,
        foldSealChecksum(*bytesAt(*s.backend, s.layout().foldSealKey(first.generation, first.attempt))));
    EXPECT_EQ(stats.head.round, stateOf(*s.backend, s.layout()).round);
    EXPECT_EQ(stats.head.gc_id, kGc);
    EXPECT_EQ(stats.head.server_root_id, "test");
    EXPECT_EQ(stats.head.namespaces_live, std::optional<uint64_t>(2));
    EXPECT_EQ(stats.head.namespaces_creating, std::optional<uint64_t>(0));
    EXPECT_EQ(stats.head.namespaces_removing, std::optional<uint64_t>(0));
    EXPECT_EQ(stats.head.namespaces_stuck_removing, std::optional<uint64_t>(0));
    EXPECT_EQ(stats.head.namespaces_held, std::optional<uint64_t>(0));
    EXPECT_EQ(stats.head.server_roots_live, std::optional<uint64_t>(1));
    EXPECT_EQ(stats.head.server_roots_fenced, std::optional<uint64_t>(0));
    EXPECT_EQ(stats.head.ref_log_objects, std::optional<uint64_t>(logs_before_first));
    EXPECT_EQ(stats.head.blobs_condemned, std::optional<uint64_t>(0));
    EXPECT_EQ(stats.head.blobs_condemned_stored_bytes, std::optional<uint64_t>(0));
    EXPECT_EQ(stats.head.oldest_candidate_condemn_round, std::nullopt);
    expectReferencedAsCounted(stats, s);
    EXPECT_EQ(gc.poolStatistics().head(), std::optional<FoldStatsHead>(stats.head)) << "the commit publishes the head";
    EXPECT_EQ(phases.last().at(GcKey::statistics_bytes), bytesAt(*s.backend, statsKeyOf(s.layout(), first))->size());
    EXPECT_EQ(phases.last().at(GcKey::is_statistics_written), 1u);
    EXPECT_EQ(phases.last().at(GcKey::is_parent_statistics_loaded), 0u);
    EXPECT_EQ(phases.last().at(GcKey::gc_shards_without_counts), 0u);

    /// The drop leaves `zero[0]` and `zero[1]` without a reference: two condemned rows, each with its body.
    s.publish(kNsA, "t3", {zero[2], one[2]});
    s.drop("t1");
    const uint64_t logs_before_second = refLogObjects(*s.backend, s.layout());
    const RoundReport condemning = foldRound(gc);
    const FoldStats condemned = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(condemned.head.ref_log_objects, std::optional<uint64_t>(logs_before_second));
    EXPECT_EQ(condemned.head.blobs_condemned, std::optional<uint64_t>(2));
    const uint64_t condemned_bytes = storedSize(*s.backend, s.layout().blobKey(blobOf(zero[0])))
        + storedSize(*s.backend, s.layout().blobKey(blobOf(zero[1])));
    EXPECT_EQ(condemned.head.blobs_condemned_stored_bytes, std::optional<uint64_t>(condemned_bytes));
    expectReferencedAsCounted(condemned, s);
    EXPECT_EQ(phases.last().at(GcKey::is_parent_statistics_loaded), 1u);
    uint64_t preview_bytes = 0;
    for (const auto & row : gc.previewDeletes().deletes)
        if (row.state == Gc::PreviewBlobState::Candidate || row.state == Gc::PreviewBlobState::Pending)
            preview_bytes += row.size;
    EXPECT_EQ(condemned.head.blobs_condemned_stored_bytes, std::optional<uint64_t>(preview_bytes));

    /// The next round deletes both bodies; the rows stand until their intents go, and add no bytes.
    foldRound(gc);
    const FoldStats standing = adoptedStats(*s.backend, s.layout());
    EXPECT_TRUE(blobAbsent(*s.backend, s.layout(), hashOf(zero[0])));
    EXPECT_EQ(standing.head.blobs_condemned, std::optional<uint64_t>(2));
    EXPECT_EQ(standing.head.blobs_condemned_stored_bytes, std::optional<uint64_t>(0));
    size_t standing_rows = 0;
    for (const auto & row : gc.previewDeletes().deletes)
        standing_rows += row.state == Gc::PreviewBlobState::Standing;
    EXPECT_EQ(standing_rows, 2u);
    expectReferencedAsCounted(standing, s);
    EXPECT_GT(condemning.round, 0u);
}

/// A row waiting for its intent is a candidate; its round is the oldest candidate round.
TEST(CASGCPoolStatistics, CandidateRowsGiveTheOldestRoundAndTheirBytes)
{
    Scenario s(/*max_defer_rounds=*/0, /*intent_create_budget=*/1);
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0], zero[1]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    s.drop("t1");
    foldRound(gc);
    const FoldStats stats = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(stats.head.blobs_condemned, std::optional<uint64_t>(2));
    uint64_t preview_bytes = 0;
    std::optional<uint64_t> oldest_candidate;
    for (const auto & row : gc.previewDeletes().deletes)
    {
        if (row.state == Gc::PreviewBlobState::Candidate)
            oldest_candidate = std::min(oldest_candidate.value_or(row.condemn_round), row.condemn_round);
        if (row.state == Gc::PreviewBlobState::Candidate || row.state == Gc::PreviewBlobState::Pending)
            preview_bytes += row.size;
    }
    ASSERT_TRUE(oldest_candidate.has_value()) << "the intent budget left no candidate row";
    EXPECT_EQ(stats.head.oldest_candidate_condemn_round, oldest_candidate);
    EXPECT_EQ(stats.head.oldest_candidate_condemn_round, std::optional<uint64_t>(stats.head.round));
    EXPECT_EQ(stats.head.blobs_condemned_stored_bytes, std::optional<uint64_t>(preview_bytes));
    EXPECT_EQ(stats.head.blobs_condemned_stored_bytes,
        std::optional<uint64_t>(storedSize(*s.backend, s.layout().blobKey(blobOf(zero[0])))
            + storedSize(*s.backend, s.layout().blobKey(blobOf(zero[1])))));
}

/// A shard with no run is zero, a carried shard keeps its line from the parent, and a shard whose parent
/// line is unknown stays unknown until a round reduces it. The pool totals come from the seal and stay known.
TEST(CASGCPoolStatistics, CarriedShardKeepsItsLineAndTheSealKeepsTheTotals)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 4);
    const std::vector<uint64_t> one = blobsInShard(1, 4);
    s.publish(kNsA, "t1", {zero[0], zero[1]});
    Gc gc(s.store, kGc);
    StatisticsPhaseRows phases;
    gc.setPhaseSink(phases.sink());
    foldRound(gc);
    const FoldStats only_zero = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(only_zero.shards[1].blobs_referenced, std::optional<uint64_t>(0)) << "a shard with no run is zero";
    expectReferencedAsCounted(only_zero, s);

    s.publish(kNsA, "t2", {one[0], one[1], one[2]});
    foldRound(gc);
    s.publish(kNsB, "t3", {one[3]});
    foldRound(gc);
    const FoldStats carried = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(carried.shards[0], only_zero.shards[0]) << "shard 0 was carried twice";
    expectReferencedAsCounted(carried, s);

    /// A restarted leader finds no parent object: the carried shard is unknown, the totals are the seal's.
    removeKey(*s.backend, statsKeyOf(s.layout(), adoptedOf(*s.backend, s.layout())));
    Gc restarted(s.store, kGc);
    restarted.setPhaseSink(phases.sink());
    s.drop("t3");
    foldRound(restarted);
    const FoldStats unknown = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(unknown.shards[0].blobs_referenced, std::nullopt);
    EXPECT_EQ(unknown.shards[0].blob_references, std::nullopt);
    EXPECT_EQ(unknown.shards[1].blobs_referenced, std::optional<uint64_t>(s.referenced(1).first));
    EXPECT_EQ(unknown.head.blobs_referenced, std::optional<uint64_t>(s.referenced().first));
    EXPECT_EQ(unknown.head.blob_references, std::optional<uint64_t>(s.referenced().second));
    EXPECT_EQ(unknown.head.namespaces_live, std::optional<uint64_t>(2)) << "tier A is complete without a parent";
    EXPECT_EQ(phases.last().at(GcKey::gc_shards_without_counts), 1u);
    EXPECT_EQ(phases.last().at(GcKey::is_parent_statistics_loaded), 0u);

    /// The shard returns when a round reduces it.
    s.drop("t1");
    foldRound(restarted);
    expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
    EXPECT_EQ(phases.last().at(GcKey::gc_shards_without_counts), 0u);
}

/// A leader that regained the lease after another leader folded does not continue from the snapshot it held,
/// whose line of a shard the other leader changed: the shard it carries has no count.
TEST(CASGCPoolStatistics, RegainedLeaseDoesNotReuseTheHeldSnapshot)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 3);
    const std::vector<uint64_t> one = blobsInShard(1, 3);
    Gc first(s.store, kGcA);
    Gc second(s.store, kGcB);
    s.publish(kNsA, "t1", {zero[0], one[0]});
    foldRound(first);
    const FoldStats held = adoptedStats(*s.backend, s.layout());

    /// The other leader changes shard 1, so the held line of shard 1 is stale.
    EXPECT_FALSE(runRegularRoundReclaiming(second).acquired_lease);
    s.publish(kNsB, "t2", {one[1], one[2]});
    stealLease(second);
    ASSERT_EQ(stateOf(*s.backend, s.layout()).lease.owner, kGcB);
    ASSERT_NE(adoptedStats(*s.backend, s.layout()).shards[1], held.shards[1]);

    /// Back to the first leader, whose fold carries shard 1.
    EXPECT_FALSE(runRegularRoundReclaiming(first).acquired_lease);
    s.publish(kNsA, "t3", {zero[1]});
    const String other_key = statsKeyOf(s.layout(), adoptedOf(*s.backend, s.layout()));
    const uint64_t other_reads = s.backend->getCount(other_key);
    stealLease(first);
    ASSERT_EQ(stateOf(*s.backend, s.layout()).lease.owner, kGcA);
    EXPECT_EQ(s.backend->getCount(other_key), other_reads);
    const FoldStats regained = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(regained.shards[0].blobs_referenced, std::optional<uint64_t>(s.referenced(0).first));
    EXPECT_EQ(regained.shards[1].blobs_referenced, std::nullopt);
    EXPECT_EQ(regained.head.blobs_referenced, std::optional<uint64_t>(s.referenced().first));
    EXPECT_EQ(regained.head.blob_references, std::optional<uint64_t>(s.referenced().second));
}

/// A failed write, then the next fold of the same leader continues from memory and writes a full object.
/// A follower shows nothing in between.
TEST(CASGCPoolStatistics, FailedWriteKeepsTheCandidateForTheNextFold)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    const std::vector<uint64_t> one = blobsInShard(1, 2);
    s.publish(kNsA, "t1", {zero[0], one[0]});
    Gc gc(s.store, kGc);
    StatisticsPhaseRows phases;
    gc.setPhaseSink(phases.sink());
    foldRound(gc);

    const GcState state = stateOf(*s.backend, s.layout());
    const AdoptedFold failing{.generation = state.snap_generation + 1, .attempt = state.lease.seq + 1};
    s.backend->failNextWriteWith(statsKeyOf(s.layout(), failing), std::make_exception_ptr(std::runtime_error("injected")));
    s.publish(kNsA, "t2", {zero[1]});
    EXPECT_NO_THROW(foldRound(gc));
    ASSERT_EQ(adoptedOf(*s.backend, s.layout()), failing);
    EXPECT_FALSE(bytesAt(*s.backend, statsKeyOf(s.layout(), failing)).has_value());
    EXPECT_EQ(phases.last().at(GcKey::is_statistics_written), 0u);
    EXPECT_EQ(gc.poolStatistics().head(), std::nullopt) << "an unwritten head is not shown";

    auto follower_pool = openStatsPool(s.backend, "follower");
    Gc follower_gc(follower_pool, kGcB);
    PoolStatisticsFollower follower;
    follower.refresh(*follower_pool, follower_gc.poolStatistics(), sightingOf(follower_gc, failing));
    EXPECT_EQ(follower_gc.poolStatistics().head(), std::nullopt);

    /// The next fold carries shard 1, which only the candidate in memory knows.
    s.publish(kNsB, "t3", {zero[0]});
    const uint64_t reads_before = s.backend->getCount(statsKeyOf(s.layout(), failing));
    foldRound(gc);
    EXPECT_EQ(s.backend->getCount(statsKeyOf(s.layout(), failing)), reads_before) << "continued from memory";
    EXPECT_EQ(phases.last().at(GcKey::is_parent_statistics_loaded), 1u);
    expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
}

/// A body of another round at the key of this fold: the round commits, the statistics are not shown, and the next fold
/// writes a full object from memory.
TEST(CASGCPoolStatistics, ForeignBodyAtTheKeyIsNotTakenAsWritten)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    const std::vector<uint64_t> one = blobsInShard(1, 2);
    s.publish(kNsA, "t1", {zero[0], one[0]});
    Gc gc(s.store, kGc);
    StatisticsPhaseRows phases;
    gc.setPhaseSink(phases.sink());
    foldRound(gc);
    const GcState state = stateOf(*s.backend, s.layout());
    const AdoptedFold next{.generation = state.snap_generation + 1, .attempt = state.lease.seq + 1};
    putRaw(*s.backend, statsKeyOf(s.layout(), next), "a foreign body");

    s.publish(kNsA, "t2", {zero[1]});
    EXPECT_NO_THROW(foldRound(gc));
    ASSERT_EQ(adoptedOf(*s.backend, s.layout()), next);
    EXPECT_EQ(bytesAt(*s.backend, statsKeyOf(s.layout(), next)), std::optional<String>("a foreign body"));
    EXPECT_EQ(phases.last().at(GcKey::is_statistics_written), 0u);
    EXPECT_EQ(gc.poolStatistics().head(), std::nullopt);

    s.publish(kNsB, "t3", {zero[0]});
    foldRound(gc);
    expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
}

/// A suppressed round counts what it folded; a deferred round writes nothing and keeps the head.
TEST(CASGCPoolStatistics, SuppressedRoundCountsAndDeferredRoundWritesNothing)
{
    Scenario s(/*max_defer_rounds=*/8);
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const size_t objects = statsObjectCount(*s.backend);
    const auto head = gc.poolStatistics().head();
    ASSERT_TRUE(head.has_value());

    const RoundReport deferred = runRegularRoundReclaiming(gc);
    ASSERT_TRUE(deferred.deferred);
    EXPECT_EQ(statsObjectCount(*s.backend), objects);
    EXPECT_EQ(gc.poolStatistics().head(), head);
    ASSERT_TRUE(deferred.adopted_fold_seen.has_value());
    EXPECT_EQ(deferred.adopted_fold_seen->fold, adoptedOf(*s.backend, s.layout()));

    s.publish(kNsA, "t2", {zero[1]});
    const RoundReport suppressed = gc.runRegularRound({}, /*allow_steal=*/true, UniversePolicy::StageA_Suppressed);
    ASSERT_TRUE(suppressed.acquired_lease);
    ASSERT_FALSE(suppressed.deferred);
    EXPECT_EQ(statsObjectCount(*s.backend), objects + 1);
    expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
}

namespace
{
PoolPayloadSums adoptedSums(Scenario & s);
}

/// A lost commit never publishes its candidate, and the next fold continues from the adopted snapshot; a
/// commit whose answer was lost after it landed publishes.
TEST(CASGCPoolStatistics, LostCommitDropsTheCandidateAndALandedCommitPublishes)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 3);
    const std::vector<uint64_t> one = blobsInShard(1, 2);
    s.publish(kNsA, "t1", {zero[0], one[0]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    const auto shown = gc.poolStatistics().head();
    const String state_key = s.layout().gcStateKey();

    bool refuse = true;
    gc.setRoundPointHookForTest([&](const Gc::RoundPointSiteForTest & site)
    {
        if (site.point == Gc::RoundPointForTest::AfterRequestsBeforeCommit && refuse)
            s.backend->refuseNextWrite(state_key);
    });
    s.publish(kNsA, "t2", {zero[1]});
    expectThrowsCode(DB::ErrorCodes::ABORTED, [&] { (void)runRegularRoundReclaiming(gc); });
    refuse = false;
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()), adopted);
    EXPECT_EQ(gc.poolStatistics().head(), shown) << "the candidate of a lost commit is not shown";

    const uint64_t reads_before = s.backend->getCount(statsKeyOf(s.layout(), adopted));
    foldRound(gc);
    EXPECT_EQ(s.backend->getCount(statsKeyOf(s.layout(), adopted)), reads_before)
        << "the held snapshot still describes the adopted seal";
    expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
    EXPECT_EQ(adoptedSums(s), s.oracle()) << "the round after the lost commit continues from the adopted sums";

    bool lose_answer = true;
    gc.setRoundPointHookForTest([&](const Gc::RoundPointSiteForTest & site)
    {
        if (site.point == Gc::RoundPointForTest::AfterRequestsBeforeCommit && lose_answer)
            s.backend->injectAmbiguousLandedWrite(state_key);
    });
    s.publish(kNsB, "t3", {zero[2]});
    foldRound(gc);
    lose_answer = false;
    const FoldStats landed = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(gc.poolStatistics().head(), std::optional<FoldStatsHead>(landed.head));
    expectReferencedAsCounted(landed, s);
}

/// A stop after the seal and before the statistics write leaves no object; a stop before the commit leaves one under an
/// attempt nobody adopts. The next fold continues either way.
TEST(CASGCPoolStatistics, StopAfterTheSealOrBeforeTheCommit)
{
    for (const auto point : {Gc::RoundPointForTest::AfterFoldSeal, Gc::RoundPointForTest::AfterRequestsBeforeCommit})
    {
        SCOPED_TRACE(static_cast<int>(point));
        Scenario s;
        const std::vector<uint64_t> zero = blobsInShard(0, 3);
        const std::vector<uint64_t> one = blobsInShard(1, 2);
        s.publish(kNsA, "t1", {zero[0], one[0]});
        Gc gc(s.store, kGc);
        foldRound(gc);
        const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
        const GcState state = stateOf(*s.backend, s.layout());
        const AdoptedFold stopped{.generation = state.snap_generation + 1, .attempt = state.lease.seq + 1};

        bool stop = true;
        gc.setRoundPointHookForTest([&](const Gc::RoundPointSiteForTest & site)
        {
            if (site.point == point && stop)
                throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped by the test");
        });
        s.publish(kNsA, "t2", {zero[1]});
        expectThrowsCodeWithMessage(DB::ErrorCodes::ABORTED, "stopped by the test", [&] { (void)runRegularRoundReclaiming(gc); });
        stop = false;
        EXPECT_EQ(adoptedOf(*s.backend, s.layout()), adopted);
        EXPECT_EQ(bytesAt(*s.backend, statsKeyOf(s.layout(), stopped)).has_value(),
                  point == Gc::RoundPointForTest::AfterRequestsBeforeCommit);

        s.publish(kNsB, "t3", {zero[2]});
        foldRound(gc);
        expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
        EXPECT_EQ(adoptedSums(s), s.oracle()) << "the next fold continues from the adopted sums, not the stopped attempt's";
    }
}

/// Retention and the hand-off reclaim take the statistics objects with their generation prefixes.
TEST(CASGCPoolStatistics, PruneAndHandOffLeaveNoObjectBehind)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 12);
    const std::vector<uint64_t> one = blobsInShard(1, 2);
    s.publish(kNsB, "carried", {one[0]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const uint64_t carried_run_generation = adoptedOf(*s.backend, s.layout()).generation;
    ASSERT_TRUE(bytesAt(*s.backend, statsKeyOf(s.layout(), adoptedOf(*s.backend, s.layout()))).has_value());
    for (size_t i = 0; i < 8; ++i)
    {
        s.publish(kNsA, "z" + std::to_string(i), {zero[i]});
        foldRound(gc);
    }
    /// Shard 1 moves off the generation its run was carried from since the first fold.
    s.publish(kNsB, "moved", {one[1]});
    foldRound(gc);
    s.publish(kNsA, "z8", {zero[8]});
    foldRound(gc);

    std::set<String> attempts_with_stats;
    std::set<String> attempts_with_seal;
    for (const String & key : generationKeys(*s.backend))
    {
        const String attempt_prefix = key.substr(0, key.rfind('/') + 1);
        if (key.ends_with("/fold_stats.zst"))
            attempts_with_stats.insert(attempt_prefix);
        if (key == attempt_prefix + "fold_seal" + String(storedSuffix(FormatId::FoldSeal)))
            attempts_with_seal.insert(attempt_prefix);
    }
    for (const String & attempt : attempts_with_stats)
        EXPECT_TRUE(attempts_with_seal.contains(attempt)) << "a statistics object outlived its seal under " << attempt;
    EXPECT_LE(attempts_with_stats.size(), 3u);
    for (const String & key : generationKeys(*s.backend))
        EXPECT_FALSE(key.starts_with(s.layout().gcGenPrefix(carried_run_generation))) << key;
    expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
}

/// The rebuild round writes a statistics object that counts every shard and shows its head; the next fold continues
/// from the held object.
TEST(CASGCPoolStatistics, RebuildRoundWritesACompleteObject)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    const std::vector<uint64_t> one = blobsInShard(1, 2);
    s.publish(kNsA, "t1", {zero[0], one[0]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const size_t objects = statsObjectCount(*s.backend);

    const RebuildReport rebuilt = gc.runRebuildRound(/*force=*/true, {}, nullptr, {});
    ASSERT_TRUE(rebuilt.performed) << rebuilt.refusal;
    const AdoptedFold rebuilt_fold = adoptedOf(*s.backend, s.layout());
    EXPECT_EQ(statsObjectCount(*s.backend), objects + 1);
    const FoldStats written = adoptedStats(*s.backend, s.layout());
    expectReferencedAsCounted(written, s);
    EXPECT_EQ(written.head.generation, rebuilt_fold.generation);
    EXPECT_EQ(written.head.namespaces_live, std::optional<uint64_t>(1));
    EXPECT_EQ(written.head.blobs_condemned, std::optional<uint64_t>(0));
    ASSERT_TRUE(gc.poolStatistics().head().has_value());
    EXPECT_EQ(*gc.poolStatistics().head(), written.head);

    /// The next fold continues from the held object, so it reads no statistics object.
    s.publish(kNsB, "t2", {one[1]});
    const uint64_t reads_before = s.backend->getCount(statsKeyOf(s.layout(), rebuilt_fold));
    foldRound(gc);
    EXPECT_EQ(s.backend->getCount(statsKeyOf(s.layout(), rebuilt_fold)), reads_before);
    const FoldStats after = adoptedStats(*s.backend, s.layout());
    expectReferencedAsCounted(after, s);
    EXPECT_EQ(after.head.namespaces_live, std::optional<uint64_t>(2));
}

namespace
{

/// The age of the oldest `Removing` namespace, as `system.cas_gc` and the metrics show it.
std::optional<uint64_t> removingGaugeOf(const FoldStatsHead & head)
{
    for (const DiskMetric & metric : poolStatisticsMetrics(head, head.written_at_ms))
        if (metric.name == "CASPoolNamespacesRemovingOldestAgeRounds")
            return static_cast<uint64_t>(metric.value);
    return std::nullopt;
}

std::optional<uint64_t> removingAgeOf(const FoldStatsHead & head)
{
    std::optional<uint64_t> age;
    forEachPoolStatistic(head, [&](std::string_view name, const std::optional<uint64_t> & value)
    {
        if (name == "namespaces_removing_oldest_age_rounds")
            age = value;
    });
    return age;
}

}

/// A namespace dropped and not yet dismantled: its age grows by one per GC round, the oldest of two is shown, and the
/// age is gone with the last such row.
TEST(CASGCPoolStatistics, OldestRemovingNamespaceAgesByOnePerRoundAndEndsWithTheRow)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0]});
    s.publish(kNsB, "t2", {zero[1]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    EXPECT_EQ(adoptedStats(*s.backend, s.layout()).head.oldest_removing_round, std::nullopt);
    EXPECT_EQ(adoptedStats(*s.backend, s.layout()).head.namespaces_removing, std::optional<uint64_t>(0));

    const uint64_t dropped_a = stateOf(*s.backend, s.layout()).round;
    s.startRemoving(kNsA, dropped_a);
    for (uint64_t age = 1; age <= 3; ++age)
    {
        foldRound(gc);
        const FoldStatsHead head = adoptedStats(*s.backend, s.layout()).head;
        ASSERT_EQ(head.namespaces_removing, std::optional<uint64_t>(1)) << "the row must outlive the round";
        EXPECT_EQ(head.oldest_removing_round, std::optional<uint64_t>(dropped_a));
        EXPECT_EQ(removingAgeOf(head), std::optional<uint64_t>(age));
        EXPECT_EQ(removingGaugeOf(head), removingAgeOf(head)) << "the gauge and the column show one age";
    }

    s.startRemoving(kNsB, stateOf(*s.backend, s.layout()).round);
    foldRound(gc);
    const FoldStatsHead two = adoptedStats(*s.backend, s.layout()).head;
    EXPECT_EQ(two.namespaces_removing, std::optional<uint64_t>(2));
    EXPECT_EQ(two.oldest_removing_round, std::optional<uint64_t>(dropped_a)) << "the older of the two";
    EXPECT_EQ(removingAgeOf(two), std::optional<uint64_t>(4));

    s.eraseFromCatalog(kNsA);
    foldRound(gc);
    const FoldStatsHead only_b = adoptedStats(*s.backend, s.layout()).head;
    EXPECT_EQ(only_b.namespaces_removing, std::optional<uint64_t>(1));
    EXPECT_EQ(removingAgeOf(only_b), std::optional<uint64_t>(2)) << "the age of the newer row now";

    s.eraseFromCatalog(kNsB);
    foldRound(gc);
    const FoldStatsHead none = adoptedStats(*s.backend, s.layout()).head;
    EXPECT_EQ(none.namespaces_removing, std::optional<uint64_t>(0));
    EXPECT_EQ(none.oldest_removing_round, std::nullopt);
    EXPECT_EQ(removingAgeOf(none), std::nullopt);
    EXPECT_EQ(removingGaugeOf(none), std::nullopt);
    EXPECT_EQ(gc.poolStatistics().head(), std::optional<FoldStatsHead>(none));
}

/// The rebuild round counts the catalog with the same helper: it records the same `oldest_removing_round`.
TEST(CASGCPoolStatistics, RebuildRoundRecordsTheSameOldestRemovingRound)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0]});
    s.publish(kNsB, "t2", {zero[1]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const uint64_t dropped = stateOf(*s.backend, s.layout()).round;
    s.startRemoving(kNsA, dropped);
    foldRound(gc);
    const FoldStatsHead folded = adoptedStats(*s.backend, s.layout()).head;
    ASSERT_EQ(folded.oldest_removing_round, std::optional<uint64_t>(dropped));

    const RebuildReport rebuilt = gc.runRebuildRound(/*force=*/true, {}, nullptr, {});
    ASSERT_TRUE(rebuilt.performed) << rebuilt.refusal;
    const FoldStatsHead after = adoptedStats(*s.backend, s.layout()).head;
    EXPECT_EQ(after.namespaces_removing, std::optional<uint64_t>(1));
    EXPECT_EQ(after.oldest_removing_round, folded.oldest_removing_round);
    EXPECT_EQ(removingAgeOf(after), std::optional<uint64_t>(after.round - dropped));
}

/// A `Removing` namespace with no cleanup evidence counts as stuck once its age at the round the head is published for
/// reaches `gc_stuck_removal_rounds`, the age the head shows; a rebuild counts it the same way.
TEST(CASGCPoolStatistics, StuckRemovalIsCountedAtThePublishedRound)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0]});
    s.publish(kNsB, "t2", {zero[1]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const uint64_t threshold = s.store->poolConfig().gc_stuck_removal_rounds;
    ASSERT_GT(threshold, 1u);
    s.startRemoving(kNsA, stateOf(*s.backend, s.layout()).round);
    for (;;)
    {
        foldRound(gc);
        const FoldStatsHead head = adoptedStats(*s.backend, s.layout()).head;
        const std::optional<uint64_t> age = removingAgeOf(head);
        ASSERT_TRUE(age.has_value());
        EXPECT_EQ(head.namespaces_stuck_removing, std::optional<uint64_t>(*age >= threshold ? 1 : 0)) << "age " << *age;
        if (*age >= threshold)
            break;
    }

    const RebuildReport rebuilt = gc.runRebuildRound(/*force=*/true, {}, nullptr, {});
    ASSERT_TRUE(rebuilt.performed) << rebuilt.refusal;
    const FoldStatsHead after = adoptedStats(*s.backend, s.layout()).head;
    EXPECT_EQ(after.namespaces_stuck_removing, std::optional<uint64_t>(1));
    ASSERT_TRUE(gc.poolStatistics().head().has_value());
    EXPECT_EQ(gc.poolStatistics().head()->namespaces_stuck_removing, std::optional<uint64_t>(1));
}

/// A rebuild whose own round is the first at which the removal reaches `gc_stuck_removal_rounds` counts it as stuck,
/// though the round it replaces did not.
TEST(CASGCPoolStatistics, RebuildAtTheStuckThresholdCountsTheRemovalAsStuck)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0]});
    s.publish(kNsB, "t2", {zero[1]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const uint64_t threshold = s.store->poolConfig().gc_stuck_removal_rounds;
    ASSERT_GT(threshold, 1u);
    s.startRemoving(kNsA, stateOf(*s.backend, s.layout()).round);
    for (;;)
    {
        foldRound(gc);
        const std::optional<uint64_t> age = removingAgeOf(adoptedStats(*s.backend, s.layout()).head);
        ASSERT_TRUE(age.has_value());
        ASSERT_LT(*age, threshold);
        if (*age + 1 == threshold)
            break;
    }
    ASSERT_EQ(adoptedStats(*s.backend, s.layout()).head.namespaces_stuck_removing, std::optional<uint64_t>(0));

    const RebuildReport rebuilt = gc.runRebuildRound(/*force=*/true, {}, nullptr, {});
    ASSERT_TRUE(rebuilt.performed) << rebuilt.refusal;
    const FoldStatsHead after = adoptedStats(*s.backend, s.layout()).head;
    ASSERT_EQ(removingAgeOf(after), std::optional<uint64_t>(threshold));
    EXPECT_EQ(after.namespaces_stuck_removing, std::optional<uint64_t>(1));
}

/// A rebuild of a pool with nothing removing publishes zero stuck removals, not an unknown figure.
TEST(CASGCPoolStatistics, RebuildPublishesZeroStuckRemovals)
{
    Scenario s;
    s.publish(kNsA, "t1", {blobsInShard(0, 1)[0]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const RebuildReport rebuilt = gc.runRebuildRound(/*force=*/true, {}, nullptr, {});
    ASSERT_TRUE(rebuilt.performed) << rebuilt.refusal;
    EXPECT_EQ(adoptedStats(*s.backend, s.layout()).head.namespaces_stuck_removing, std::optional<uint64_t>(0));
}

/// A drop that found no `gc/state` stamps round 0, which names no round: the age is unknown, not the round of the
/// pool, and no other row's round stands in for it.
TEST(CASGCPoolStatistics, RemovingNamespaceStampedWithRoundZeroHasNoAge)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0]});
    s.publish(kNsB, "t2", {zero[1]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    foldRound(gc);

    s.startRemoving(kNsA, 0);
    foldRound(gc);
    const FoldStatsHead head = adoptedStats(*s.backend, s.layout()).head;
    EXPECT_EQ(head.namespaces_removing, std::optional<uint64_t>(1));
    EXPECT_EQ(head.oldest_removing_round, std::nullopt);
    EXPECT_EQ(removingAgeOf(head), std::nullopt);

    s.startRemoving(kNsB, stateOf(*s.backend, s.layout()).round);
    foldRound(gc);
    const FoldStatsHead both = adoptedStats(*s.backend, s.layout()).head;
    EXPECT_EQ(both.namespaces_removing, std::optional<uint64_t>(2));
    EXPECT_EQ(both.oldest_removing_round, std::nullopt) << "the row without a round may be the oldest";
}

/// The row without a round sorts second in the catalog: the age is unknown whichever order the helper meets the rows in.
TEST(CASGCPoolStatistics, RemovingNamespaceWithRoundZeroSortingSecondHasNoAge)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0]});
    s.publish(kNsB, "t2", {zero[1]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    foldRound(gc);

    s.startRemoving(kNsA, stateOf(*s.backend, s.layout()).round);
    s.startRemoving(kNsB, 0);
    foldRound(gc);
    const FoldStatsHead head = adoptedStats(*s.backend, s.layout()).head;
    EXPECT_EQ(head.namespaces_removing, std::optional<uint64_t>(2));
    EXPECT_EQ(head.oldest_removing_round, std::nullopt);
    EXPECT_EQ(removingAgeOf(head), std::nullopt);
}

/// Leaders alternate with a build that writes no object. Every round commits; tier A is complete in each
/// round, and the reducer counts return shard by shard.
TEST(CASGCPoolStatistics, AlternatingWithABuildThatWritesNoObject)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 3);
    const std::vector<uint64_t> one = blobsInShard(1, 3);
    Gc current(s.store, kGcA);
    Gc older(s.store, kGcB);
    s.publish(kNsA, "t1", {zero[0], one[0]});
    foldRound(current);

    /// The older build's fold: its object is removed, as a build without the change would not have written it.
    EXPECT_FALSE(runRegularRoundReclaiming(older).acquired_lease);
    s.publish(kNsA, "t2", {zero[1]});
    stealLease(older);
    removeKey(*s.backend, statsKeyOf(s.layout(), adoptedOf(*s.backend, s.layout())));

    EXPECT_FALSE(runRegularRoundReclaiming(current).acquired_lease);
    s.publish(kNsB, "t3", {one[1]});
    EXPECT_NO_THROW(stealLease(current));
    const FoldStats after_old = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(after_old.head.namespaces_live, std::optional<uint64_t>(2));
    EXPECT_EQ(after_old.shards[0].blobs_referenced, std::nullopt);
    EXPECT_EQ(after_old.shards[1].blobs_referenced, std::optional<uint64_t>(s.referenced(1).first));

    s.publish(kNsA, "t4", {zero[2]});
    foldRound(current);
    expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
}

/// A follower reads the adopted object and the seal once per change of the adopted pair; it shows nothing
/// after a 404 or a checksum mismatch, keeps the older head when a read fails, and a takeover by a server holding only
/// a head reads nothing.
TEST(CASGCPoolStatistics, FollowerReadsOncePerAdoptedFold)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 6);
    const std::vector<uint64_t> one = blobsInShard(1, 2);
    Gc leader(s.store, kGcA);
    auto follower_pool = openStatsPool(s.backend, "follower");
    Gc follower_gc(follower_pool, kGcB);
    PoolStatisticsFollower follower;
    /// A tick of the follower while the leader is alive: its heartbeat moved since the last tick.
    const auto tick = [&]
    {
        Gc::pulseHeartbeat(*s.store, kGcA);
        const RoundReport report = runRegularRoundReclaiming(follower_gc);
        EXPECT_FALSE(report.acquired_lease);
        ASSERT_TRUE(report.adopted_fold_seen.has_value());
        EXPECT_EQ(report.adopted_fold_seen->fold, adoptedOf(*s.backend, s.layout()));
        if (report.adopted_fold_seen)
            follower.refresh(*follower_pool, follower_gc.poolStatistics(), *report.adopted_fold_seen);
    };
    const auto seal_key = [&](AdoptedFold fold) { return s.layout().foldSealKey(fold.generation, fold.attempt); };
    const auto fold_next = [&](size_t i)
    {
        s.publish(kNsA, "t" + std::to_string(i), {zero[i]});
        foldRound(leader);
        return adoptedOf(*s.backend, s.layout());
    };

    s.publish(kNsB, "base", {one[0]});
    const AdoptedFold good = fold_next(0);
    const uint64_t seal_reads_before = s.backend->getCount(seal_key(good));
    tick();
    EXPECT_EQ(s.backend->getCount(statsKeyOf(s.layout(), good)), 1u);
    EXPECT_EQ(s.backend->getCount(seal_key(good)), seal_reads_before + 1);
    EXPECT_EQ(follower_gc.poolStatistics().head(), std::optional<FoldStatsHead>(adoptedStats(*s.backend, s.layout()).head));
    const uint64_t good_reads = s.backend->getCount(statsKeyOf(s.layout(), good));
    tick();
    EXPECT_EQ(s.backend->getCount(statsKeyOf(s.layout(), good)), good_reads) << "the same pair is not read again";

    const AdoptedFold missing = fold_next(1);
    removeKey(*s.backend, statsKeyOf(s.layout(), missing));
    tick();
    tick();
    EXPECT_EQ(s.backend->getCount(statsKeyOf(s.layout(), missing)), 1u) << "a 404 is remembered for the pair";
    EXPECT_EQ(follower_gc.poolStatistics().head(), std::nullopt);

    const AdoptedFold mismatch = fold_next(2);
    FoldStats wrong = adoptedStats(*s.backend, s.layout());
    wrong.head.seal_checksum += 1;
    putRaw(*s.backend, statsKeyOf(s.layout(), mismatch), sealObject(FormatId::FoldStats, encodeFoldStats(wrong)));
    tick();
    EXPECT_EQ(follower_gc.poolStatistics().head(), std::nullopt) << "a head bound to another seal is never shown";

    const AdoptedFold shown = fold_next(3);
    tick();
    ASSERT_TRUE(follower_gc.poolStatistics().holds(shown));
    const AdoptedFold unread = fold_next(4);
    s.backend->failNextReadWith(statsKeyOf(s.layout(), unread), std::make_exception_ptr(std::runtime_error("injected")));
    tick();
    EXPECT_TRUE(follower_gc.poolStatistics().holds(shown)) << "a failed read keeps the older head";
    tick();
    EXPECT_TRUE(follower_gc.poolStatistics().holds(unread));

    /// The follower holds only a head, which never continues a fold: its first fold as leader carries shard 1 unknown.
    const uint64_t reads_before = s.backend->getCount(statsKeyOf(s.layout(), unread));
    s.publish(kNsA, "t5", {zero[5]});
    stealLease(follower_gc);
    ASSERT_EQ(stateOf(*s.backend, s.layout()).lease.owner, kGcB);
    EXPECT_EQ(s.backend->getCount(statsKeyOf(s.layout(), unread)), reads_before);
    const FoldStats taken_over = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(taken_over.shards[0].blobs_referenced, std::optional<uint64_t>(s.referenced(0).first));
    EXPECT_EQ(taken_over.shards[1].blobs_referenced, std::nullopt);
}

/// A follower shows what it read for the pair `gc/state` adopts, even when that pair is of an older generation than the
/// head it shows, as after a recovery that numbered the adopted fold from surviving artifacts.
TEST(CASGCPoolStatistics, FollowerClearsAHeadOfANewerGenerationThanTheAdoptedFold)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    Gc leader(s.store, kGcA);
    auto follower_pool = openStatsPool(s.backend, "follower");
    Gc follower_gc(follower_pool, kGcB);
    PoolStatisticsFollower follower;
    s.publish(kNsA, "t0", {zero[0]});
    foldRound(leader);
    const AdoptedFold older = adoptedOf(*s.backend, s.layout());
    s.publish(kNsA, "t1", {zero[1]});
    foldRound(leader);
    const AdoptedFold newer = adoptedOf(*s.backend, s.layout());
    follower.refresh(*follower_pool, follower_gc.poolStatistics(), sightingOf(follower_gc, newer));
    ASSERT_TRUE(follower_gc.poolStatistics().holds(newer));

    removeKey(*s.backend, statsKeyOf(s.layout(), older));
    follower.refresh(*follower_pool, follower_gc.poolStatistics(), sightingOf(follower_gc, older));
    EXPECT_EQ(follower_gc.poolStatistics().head(), std::nullopt) << "the adopted fold has no statistics";
}

/// A follower's read that a round of the same server overtakes publishes nothing: the round, which took the lease and
/// committed a fold whose statistics write failed, cleared the head while the follower's seal read was in flight.
TEST(CASGCPoolStatistics, FollowerReadOvertakenByALocalRoundPublishesNothing)
{
    auto backend = std::make_shared<TimeTakingBackend>();
    Scenario s(/*max_defer_rounds=*/0, /*intent_create_budget=*/0, backend);
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    Gc leader(s.store, kGcA);
    auto follower_pool = openStatsPool(s.backend, "follower");
    Gc follower_gc(follower_pool, kGcB);
    PoolStatisticsFollower follower;
    s.publish(kNsA, "t0", {zero[0]});
    foldRound(leader);
    const RoundReport tick = runRegularRoundReclaiming(follower_gc);
    ASSERT_FALSE(tick.acquired_lease);
    ASSERT_TRUE(tick.adopted_fold_seen.has_value());
    const AdoptedFold followed = tick.adopted_fold_seen->fold;

    /// While the follower reads the seal, the leader stays idle and the follower's next round steals the lease.
    bool overtaken = false;
    backend->armWith(TimeTakingBackend::Verb::Read,
        [&](const String & key) { return key == s.layout().foldSealKey(followed.generation, followed.attempt); },
        [&]
        {
            const GcState state = stateOf(*s.backend, s.layout());
            const AdoptedFold failing{.generation = state.snap_generation + 1, .attempt = state.lease.seq + 1};
            s.backend->failNextWriteWith(statsKeyOf(s.layout(), failing), std::make_exception_ptr(std::runtime_error("injected")));
            s.publish(kNsA, "t1", {zero[1]});
            stealLease(follower_gc);
            overtaken = adoptedOf(*s.backend, s.layout()) == failing;
        });
    follower.refresh(*follower_pool, follower_gc.poolStatistics(), *tick.adopted_fold_seen);
    ASSERT_TRUE(overtaken) << "positive control: the round committed during the seal read";
    EXPECT_EQ(follower_gc.poolStatistics().head(), std::nullopt) << "the overtaken read republished an older head";
}

/// A follower's read sends one attempt per request, so a slow store delays the scheduler's next lease observation by
/// at most one attempt of each of its two reads. A failed read keeps the older head and is tried again later.
TEST(CASGCPoolStatistics, FollowerReadOfASlowStoreSendsOneAttempt)
{
    for (const bool slow_seal : {false, true})
    {
        SCOPED_TRACE(slow_seal);
        /// The armed backend calls the predicate until the pools are destroyed, so its state is declared first.
        std::atomic<bool> slow{true};
        auto backend = std::make_shared<TimeTakingBackend>();
        Scenario s(/*max_defer_rounds=*/0, /*intent_create_budget=*/0, backend);
        Gc leader(s.store, kGcA);
        s.publish(kNsA, "t0", {blobsInShard(0, 1)[0]});
        foldRound(leader);
        const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
        auto follower_pool = openStatsPool(s.backend, "follower");
        auto clock = VirtualRetryClock::installOn(follower_pool);
        backend->useClock(clock);
        Gc follower_gc(follower_pool, kGcB);
        PoolStatisticsFollower follower;

        constexpr uint64_t kAttemptMs = 20'000;
        const String slowed = slow_seal ? s.layout().foldSealKey(adopted.generation, adopted.attempt) : statsKeyOf(s.layout(), adopted);
        backend->arm(TimeTakingBackend::Verb::Read, [&slow, slowed](const String & key) { return slow && key == slowed; }, kAttemptMs,
            /*times=*/1000, TimeTakingBackend::Ending::LostBeforeLanding);
        const size_t journal_before = backend->seenCount();
        const uint64_t started_ms = clock->nowMs();
        follower.refresh(*follower_pool, follower_gc.poolStatistics(), sightingOf(follower_gc, adopted));
        EXPECT_LE(clock->nowMs() - started_ms, kAttemptMs + 1);
        EXPECT_EQ(backend->seenSince(journal_before, TimeTakingBackend::Verb::Read, slowed), 1u);
        EXPECT_EQ(follower_gc.poolStatistics().head(), std::nullopt);

        slow = false;
        follower.refresh(*follower_pool, follower_gc.poolStatistics(), sightingOf(follower_gc, adopted));
        EXPECT_TRUE(follower_gc.poolStatistics().holds(adopted));
    }
}

/// A follower whose scheduler was asked to stop sends no read: the first attempt of a read is not checked for a stop.
TEST(CASGCPoolStatistics, StoppedFollowerSendsNoRead)
{
    Scenario s;
    Gc leader(s.store, kGcA);
    s.publish(kNsA, "t0", {blobsInShard(0, 1)[0]});
    foldRound(leader);
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    auto follower_pool = openStatsPool(s.backend, "follower");
    Gc follower_gc(follower_pool, kGcB);
    PoolStatisticsFollower follower;

    const uint64_t reads_before = s.backend->getCount(statsKeyOf(s.layout(), adopted));
    {
        const auto owner = OwnerScope::background([] { throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped by the test"); });
        follower.refresh(*follower_pool, follower_gc.poolStatistics(), sightingOf(follower_gc, adopted));
    }
    EXPECT_EQ(s.backend->getCount(statsKeyOf(s.layout(), adopted)), reads_before);
    EXPECT_EQ(follower_gc.poolStatistics().head(), std::nullopt);
    follower.refresh(*follower_pool, follower_gc.poolStatistics(), sightingOf(follower_gc, adopted));
    EXPECT_TRUE(follower_gc.poolStatistics().holds(adopted)) << "a stopped read is tried again";
}

/// A failed statistics step, a memory limit included, neither ends the round nor ends the process: the round commits
/// and the statistics of that fold are unknown. The counts of the phase row are recorded while the scope unwinds, where
/// an escaping exception would call `std::terminate`.
TEST(CASGCPoolStatistics, FailedStatisticsStepDoesNotEndTheRound)
{
    using Step = Gc::StatisticsStepForTest;
    for (const Step step : {Step::SealChecksum, Step::ShardInput, Step::PhaseMetrics})
    {
        SCOPED_TRACE(static_cast<int>(step));
        Scenario s;
        const std::vector<uint64_t> zero = blobsInShard(0, 3);
        const std::vector<uint64_t> one = blobsInShard(1, 2);
        s.publish(kNsA, "t1", {zero[0], one[0]});
        Gc gc(s.store, kGc);
        foldRound(gc);

        size_t failures = 0;
        gc.setStatisticsStepHookForTest([&](Step at)
        {
            if (at != step)
                return;
            ++failures;
            throw DB::Exception(DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED, "injected by the test");
        });
        s.publish(kNsA, "t2", {zero[1]});
        const uint64_t round_before = stateOf(*s.backend, s.layout()).round;
        EXPECT_NO_THROW(runRegularRoundReclaiming(gc));
        gc.setStatisticsStepHookForTest({});
        EXPECT_GE(failures, 1u) << "positive control: the step ran";
        EXPECT_EQ(stateOf(*s.backend, s.layout()).round, round_before + 1);
        const AdoptedFold failed_fold = adoptedOf(*s.backend, s.layout());
        if (step == Step::PhaseMetrics)
        {
            EXPECT_EQ(gc.poolStatistics().head(), std::optional<FoldStatsHead>(adoptedStats(*s.backend, s.layout()).head))
                << "the counts of the phase row are not the statistics";
        }
        else
        {
            EXPECT_FALSE(bytesAt(*s.backend, statsKeyOf(s.layout(), failed_fold)).has_value());
            EXPECT_EQ(gc.poolStatistics().head(), std::nullopt);
        }

        s.publish(kNsB, "t3", {zero[2], one[1]});
        foldRound(gc);
        expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
    }
}

/// The log line of a statistics failure can fail too; the round still commits.
TEST(CASGCPoolStatistics, FailedReportOfAStatisticsFailureDoesNotEndTheRound)
{
    Scenario s;
    s.publish(kNsA, "t1", {blobsInShard(0, 1)[0]});
    Gc gc(s.store, kGc);
    foldRound(gc);

    const GcState state = stateOf(*s.backend, s.layout());
    const AdoptedFold failing{.generation = state.snap_generation + 1, .attempt = state.lease.seq + 1};
    s.backend->failNextWriteWith(statsKeyOf(s.layout(), failing), std::make_exception_ptr(std::runtime_error("injected")));
    size_t reports = 0;
    gc.setStatisticsStepHookForTest([&](Gc::StatisticsStepForTest at)
    {
        if (at != Gc::StatisticsStepForTest::FailureReport)
            return;
        ++reports;
        throw DB::Exception(DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED, "injected by the test");
    });
    s.publish(kNsB, "t2", {blobsInShard(1, 1)[0]});
    EXPECT_NO_THROW(runRegularRoundReclaiming(gc));
    gc.setStatisticsStepHookForTest({});
    EXPECT_GE(reports, 1u) << "positive control: the write failed and was reported";
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()), failing);
    EXPECT_EQ(gc.poolStatistics().head(), std::nullopt);
}

/// GC's requests do not depend on the mount fence, so a statistics failure while it is lost does not end the round.
TEST(CASGCPoolStatistics, StatisticsFailureWithALostMountFenceDoesNotEndTheRound)
{
    Scenario s;
    s.publish(kNsA, "t1", {blobsInShard(0, 1)[0]});
    Gc gc(s.store, kGc);
    foldRound(gc);

    s.store->tripMountLost();
    ASSERT_FALSE(s.store->mayMutate());
    const GcState state = stateOf(*s.backend, s.layout());
    const AdoptedFold failing{.generation = state.snap_generation + 1, .attempt = state.lease.seq + 1};
    s.backend->failNextWriteWith(statsKeyOf(s.layout(), failing), std::make_exception_ptr(std::runtime_error("injected")));
    s.publish(kNsB, "t2", {blobsInShard(1, 1)[0]});
    EXPECT_NO_THROW(runRegularRoundReclaiming(gc));
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()), failing);
    EXPECT_FALSE(bytesAt(*s.backend, statsKeyOf(s.layout(), failing)).has_value());
}

/// A statistics failure while the owner of the round asked to stop ends the round with the owner's verdict, before the
/// commit, as every catch that would swallow a failure does.
TEST(CASGCPoolStatistics, StatisticsFailureAfterAStopEndsTheRound)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    s.publish(kNsA, "t1", {zero[0]});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());

    std::atomic<bool> stopped{false};
    uint64_t failures_reported = 0;
    gc.setStatisticsStepHookForTest([&](Gc::StatisticsStepForTest at)
    {
        if (at == Gc::StatisticsStepForTest::FailureReport)
            ++failures_reported;
        if (at != Gc::StatisticsStepForTest::ShardInput)
            return;
        stopped = true;
        throw DB::Exception(DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED, "injected by the test");
    });
    s.publish(kNsA, "t2", {zero[1]});
    {
        /// A step that swallowed the stop would report its failure; the later checks end the round either way.
        const auto owner = OwnerScope::background([&stopped]
        {
            if (stopped)
                throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped by the test");
        });
        expectThrowsCode(DB::ErrorCodes::ABORTED, [&] { (void)runRegularRoundReclaiming(gc); });
    }
    gc.setStatisticsStepHookForTest({});
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()), adopted);
    EXPECT_EQ(failures_reported, 0u) << "a stop is not a statistics failure";
}

/// The first fold of a leader without a snapshot of the adopted seal, after a takeover or a restart, reads no statistics
/// object: its shard lines start over, and a shard it carries has no count until a fold reduces it. The pool totals come from the seal.
TEST(CASGCPoolStatistics, LeaderWithoutAHeldSnapshotReadsNoObject)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 3);
    const std::vector<uint64_t> one = blobsInShard(1, 3);
    Gc first(s.store, kGcA);
    Gc second(s.store, kGcB);
    s.publish(kNsA, "t1", {zero[0], one[0]});
    foldRound(first);
    EXPECT_FALSE(runRegularRoundReclaiming(second).acquired_lease);

    /// The takeover fold reduces shard 1 only.
    const String takeover_parent = statsKeyOf(s.layout(), adoptedOf(*s.backend, s.layout()));
    s.publish(kNsB, "t2", {one[1]});
    StatisticsPhaseRows phases;
    second.setPhaseSink(phases.sink());
    const uint64_t takeover_reads = s.backend->getCount(takeover_parent);
    stealLease(second);
    ASSERT_EQ(stateOf(*s.backend, s.layout()).lease.owner, kGcB);
    EXPECT_EQ(s.backend->getCount(takeover_parent), takeover_reads) << "the takeover read the adopted object";
    const FoldStats after_takeover = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(after_takeover.shards[0].blobs_referenced, std::nullopt);
    EXPECT_EQ(after_takeover.shards[1].blobs_referenced, std::optional<uint64_t>(s.referenced(1).first));
    EXPECT_EQ(after_takeover.head.blobs_referenced, std::optional<uint64_t>(s.referenced().first));
    EXPECT_EQ(after_takeover.head.blob_references, std::optional<uint64_t>(s.referenced().second));
    EXPECT_EQ(after_takeover.head.namespaces_live, std::optional<uint64_t>(2));
    EXPECT_EQ(phases.last().at(GcKey::is_parent_statistics_loaded), 0u);

    /// A restart of the leader: the same identity, nothing held. Its fold reduces shard 0 only.
    Gc restarted(s.store, kGcB);
    const String restart_parent = statsKeyOf(s.layout(), adoptedOf(*s.backend, s.layout()));
    s.publish(kNsA, "t3", {zero[1]});
    const uint64_t restart_reads = s.backend->getCount(restart_parent);
    foldRound(restarted);
    EXPECT_EQ(s.backend->getCount(restart_parent), restart_reads) << "the restarted leader read the adopted object";
    const FoldStats after_restart = adoptedStats(*s.backend, s.layout());
    EXPECT_EQ(after_restart.shards[0].blobs_referenced, std::optional<uint64_t>(s.referenced(0).first));
    EXPECT_EQ(after_restart.shards[1].blobs_referenced, std::nullopt);
    EXPECT_EQ(restarted.poolStatistics().head(), std::optional<FoldStatsHead>(after_restart.head));

    /// Its next fold reduces shard 1 and continues shard 0 from the snapshot it holds.
    s.publish(kNsB, "t4", {one[2]});
    foldRound(restarted);
    expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
}

/// Statistics requests delay a round by at most one request window in total, also on the first fold of a restarted
/// leader. Each attempt of a statistics request takes `kAttemptMs` and is lost, so the requests use their whole windows.
TEST(CASGCPoolStatistics, SlowStatisticsRequestsDelayTheRoundByOneWindowAtMost)
{
    /// The armed backend calls the predicate until the pool is destroyed, so its state is declared first.
    std::atomic<bool> slow{true};
    auto backend = std::make_shared<TimeTakingBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_shards = kShards,
        .gc_fold_max_defer_rounds = 0, .unsafe_remount_no_delay = true});
    auto clock = VirtualRetryClock::installOn(store);
    backend->useClock(clock);
    const Layout & layout = store->layout();
    const std::vector<uint64_t> zero = blobsInShard(0, 2);
    writeBlobBody(*backend, layout, hashOf(zero[0]));
    writeBlobBody(*backend, layout, hashOf(zero[1]));
    writeManifestRaw(*backend, layout, kNsA, ref(1, 1), {blobEntryFor("a", hashOf(zero[0]))});
    publishCommittedTransition(*backend, layout, kNsA, "t1", std::nullopt, ref(1, 1));
    {
        Gc gc(store, kGc);
        foldRound(gc);
    }
    ASSERT_EQ(statsObjectCount(*backend), 1u);

    Gc restarted(store, kGc);
    StatisticsPhaseRows phases;
    restarted.setPhaseSink(phases.sink());
    writeManifestRaw(*backend, layout, kNsA, ref(2, 1), {blobEntryFor("b", hashOf(zero[1]))});
    publishCommittedTransition(*backend, layout, kNsA, "t2", std::nullopt, ref(2, 1));
    constexpr uint64_t kAttemptMs = 20'000;
    const auto statistics_key = [&slow](const String & key) { return slow && key.ends_with("/fold_stats.zst"); };
    for (const auto verb : {TimeTakingBackend::Verb::Read, TimeTakingBackend::Verb::Write})
        backend->arm(verb, statistics_key, kAttemptMs, /*times=*/1000, TimeTakingBackend::Ending::LostBeforeLanding);
    const uint64_t started_ms = clock->nowMs();
    EXPECT_NO_THROW(foldRound(restarted));
    const uint64_t elapsed_ms = clock->nowMs() - started_ms;
    slow = false;
    EXPECT_GE(elapsed_ms, kDefaultRequestWindowMs - kAttemptMs) << "positive control: the write used its window";
    /// The attempt in flight at the deadline and the pauses around it overrun the window by less than two attempts; a
    /// second window would add a whole `kDefaultRequestWindowMs`.
    EXPECT_LT(elapsed_ms, kDefaultRequestWindowMs + 2 * kAttemptMs);
    EXPECT_EQ(phases.last().at(GcKey::is_statistics_written), 0u);
    EXPECT_EQ(statsObjectCount(*backend), 1u) << "the slow write landed nothing";
}

/// The scheduler shows the held head and whether it leads, and the duration of the last attempt that led a round.
TEST(CASGCPoolStatistics, SchedulerShowsTheHeldHead)
{
    Scenario s;
    s.publish(kNsA, "t1", {blobsInShard(0, 1)[0]});
    CasGcScheduler sched(s.store, std::chrono::seconds(1), "test::gc", "ca", {});
    EXPECT_EQ(sched.poolStatistics().head, std::nullopt);
    EXPECT_EQ(sched.liveState().last_led_round_duration_microseconds, std::nullopt);
    ASSERT_TRUE(sched.runOneRoundNow(GcRoundLogRecord::Trigger::Manual).acquired_lease);
    const CasGcScheduler::PoolStatisticsView view = sched.poolStatistics();
    EXPECT_EQ(view.head, std::optional<FoldStatsHead>(adoptedStats(*s.backend, s.layout()).head));
    EXPECT_TRUE(view.is_leader);
    EXPECT_TRUE(sched.liveState().last_led_round_duration_microseconds.has_value());
}

/// Requests on the statistics key count under the `GcState` object label.
TEST(CASGCPoolStatistics, KeyCountsAsGcState)
{
    const Layout layout{"p"};
    EXPECT_EQ(classifyCasObject(layout.foldStatsKey(3, 7), "p"), CasObject::GcState);
}

namespace
{

/// The sums the adopted fold seal carries.
PoolPayloadSums adoptedSums(Scenario & s)
{
    const AdoptedFold fold = adoptedOf(*s.backend, s.layout());
    return decodeFoldSeal(*bytesAt(*s.backend, s.layout().foldSealKey(fold.generation, fold.attempt))).payload_sums;
}

CasFoldSeal adoptedSeal(Scenario & s)
{
    const AdoptedFold fold = adoptedOf(*s.backend, s.layout());
    return decodeFoldSeal(*bytesAt(*s.backend, s.layout().foldSealKey(fold.generation, fold.attempt)));
}

uint64_t manifestStoredSize(Scenario & s, const RootNamespace & ns, const ManifestRef & manifest_ref)
{
    return storedSize(*s.backend, s.layout().manifestKey(ManifestId{ns, manifest_ref}));
}

constexpr uint64_t kBlobSizeBase = Scenario::kBlobSizeBase;

}

TEST(CASGCPoolStatistics, PrecommitAddCountsManifestAndInline)
{
    Scenario s;
    Gc gc(s.store, kGc);
    const ManifestRef manifest_ref = s.addPrecommit(kNsA, "t1", {1, 2}, {"abc", ""});
    foldRound(gc);
    const PoolPayloadSums sums = adoptedSums(s);
    EXPECT_EQ(sums, s.oracle());
    EXPECT_EQ(sums.manifests_owned, std::optional<uint64_t>(1));
    EXPECT_EQ(sums.inline_files, std::optional<uint64_t>(2)) << "an empty inline file is a file";
    EXPECT_EQ(sums.inline_payload_bytes, std::optional<uint64_t>(3));
    EXPECT_EQ(sums.manifests_owned_stored_bytes, std::optional<uint64_t>(manifestStoredSize(s, kNsA, manifest_ref)));
    EXPECT_EQ(sums.blobs_referenced, std::optional<uint64_t>(2));
    EXPECT_EQ(sums.blob_references_payload_bytes, std::optional<uint64_t>(2 * kBlobSizeBase + 3));
}

TEST(CASGCPoolStatistics, PromoteAndMoveChangeNothing)
{
    Scenario s;
    Gc gc(s.store, kGc);
    const ManifestRef manifest_ref = s.addPrecommit(kNsA, "t1", {1, 2}, {"abc"});
    foldRound(gc);
    const PoolPayloadSums before = adoptedSums(s);
    ASSERT_EQ(before, s.oracle());

    s.promote(kNsA, "t1", manifest_ref);
    foldRound(gc);
    EXPECT_EQ(adoptedSums(s), before) << "promote";

    s.moveCommitted(kNsA, "t1", "t1_moved", manifest_ref);
    foldRound(gc);
    EXPECT_EQ(adoptedSums(s), before) << "move";
    EXPECT_EQ(adoptedSums(s), s.oracle());
}

TEST(CASGCPoolStatistics, PrecommitRemovalReleases)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsB, "keep", {1}, {"xy"});
    const ManifestRef manifest_ref = s.addPrecommit(kNsA, "t1", {2, 3}, {"abc"});
    foldRound(gc);
    ASSERT_EQ(adoptedSums(s), s.oracle());

    s.removePrecommit(kNsA, "t1", manifest_ref);
    foldRound(gc);
    const PoolPayloadSums sums = adoptedSums(s);
    EXPECT_EQ(sums, s.oracle());
    EXPECT_EQ(sums.manifests_owned, std::optional<uint64_t>(1));
    EXPECT_EQ(sums.inline_files, std::optional<uint64_t>(1));
    EXPECT_EQ(sums.blob_references, std::optional<uint64_t>(1));
}


namespace
{

/// A namespace under the server root `srv`, whose watermark floor `raiseFloorOfSrv` raises so that every precommit build there is provably dead.
const RootNamespace kDeadNs{"srv/tbl"};

void raiseFloorOfSrv(Scenario & s)
{
    setWatermarkMinActive(*s.backend, s.layout(), "srv", /*writer_epoch=*/1, /*min_active_build_sequence=*/1000);
}

}

TEST(CASGCPoolStatistics, RemovedPrecommitWithoutBodyChangesNothing)
{
    Scenario s;
    raiseFloorOfSrv(s);
    Gc gc(s.store, kGc);
    s.publishSized(kNsB, "keep", {1}, {"xy"});
    const ManifestRef never_written = ref(s.next_sequence++, 1);
    addPrecommitTransition(*s.backend, s.layout(), kDeadNs, UInt128(0), "t1", std::nullopt, never_written);
    foldRound(gc);
    const PoolPayloadSums before = adoptedSums(s);
    ASSERT_EQ(before, s.oracle());

    s.removePrecommit(kDeadNs, "t1", never_written);
    foldRound(gc);
    EXPECT_EQ(adoptedSums(s), before);
}

TEST(CASGCPoolStatistics, DeadBuildSkipChangesNothing)
{
    Scenario s;
    raiseFloorOfSrv(s);
    Gc gc(s.store, kGc);
    s.publishSized(kNsB, "keep", {1}, {"xy"});
    foldRound(gc);
    const PoolPayloadSums before = adoptedSums(s);

    addPrecommitTransition(*s.backend, s.layout(), kDeadNs, UInt128(0), "t1", std::nullopt, ref(s.next_sequence++, 1));
    const RoundReport report = foldRound(gc);
    EXPECT_FALSE(report.hasAnomaly(kDeadNs, 0)) << "the dead build is skipped, not held";
    EXPECT_EQ(adoptedSums(s), before);
    EXPECT_EQ(adoptedSums(s), s.oracle());
}

/// A skipped add leaves no trace, so the removal that follows once the body has landed subtracts a manifest the sums never held.
TEST(CASGCPoolStatistics, DeadBuildSkipThenLateBodyReadsLowByOne)
{
    Scenario s;
    raiseFloorOfSrv(s);
    Gc gc(s.store, kGc);
    s.publishSized(kNsB, "keep", {1, 2, 3}, {"0123456789"});
    const ManifestRef dead = ref(s.next_sequence++, 1);
    addPrecommitTransition(*s.backend, s.layout(), kDeadNs, UInt128(0), "t1", std::nullopt, dead);
    foldRound(gc);
    ASSERT_EQ(adoptedSums(s), s.oracle());

    s.writeSized(kDeadNs, {1}, {}, dead);
    s.removePrecommit(kDeadNs, "t1", dead);
    foldRound(gc);
    const PoolPayloadSums sums = adoptedSums(s);
    const PoolPayloadSums expected = s.oracle();
    EXPECT_EQ(sums.manifests_owned, std::optional<uint64_t>(*expected.manifests_owned - 1)) << "the documented limit";
    EXPECT_EQ(sums.blobs_referenced, expected.blobs_referenced);
    EXPECT_EQ(sums.blob_references, expected.blob_references);
    EXPECT_EQ(sums.blobs_referenced_payload_bytes, expected.blobs_referenced_payload_bytes);
    EXPECT_EQ(sums.blob_references_payload_bytes, expected.blob_references_payload_bytes);
}

TEST(CASGCPoolStatistics, CommittedRemovalReleases)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "t1", {1, 2}, {"ab"});
    s.publishSized(kNsB, "t2", {2, 3}, {});
    foldRound(gc);
    ASSERT_EQ(adoptedSums(s), s.oracle());

    s.drop("t1");
    foldRound(gc);
    const PoolPayloadSums sums = adoptedSums(s);
    EXPECT_EQ(sums, s.oracle());
    EXPECT_EQ(sums.manifests_owned, std::optional<uint64_t>(1));
    EXPECT_EQ(sums.inline_files, std::optional<uint64_t>(0));
    EXPECT_EQ(sums.blobs_referenced, std::optional<uint64_t>(2));
}

TEST(CASGCPoolStatistics, RemoveNamespaceReleasesEveryOwner)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsB, "keep", {1}, {"k"});
    s.publishSized(kNsA, "t1", {1, 2}, {"ab"});
    s.publishSized(kNsA, "t2", {3}, {"cde"});
    const ManifestRef precommit = s.addPrecommit(kNsA, "t3", {4}, {"f"});
    foldRound(gc);
    ASSERT_EQ(adoptedSums(s), s.oracle());
    ASSERT_EQ(*adoptedSums(s).manifests_owned, 4u);

    RefOp remove_namespace;
    remove_namespace.kind = RefOpKind::RemoveNamespace;
    const uint64_t sequence = appendRefLogSeed(*s.backend, s.layout(), kNsA,
        {ownerTransitionOp(RefOwnerBinding{RefOwnerKind::Committed, "t1", s.live.at("t1").manifest_ref}, std::nullopt),
         ownerTransitionOp(RefOwnerBinding{RefOwnerKind::Committed, "t2", s.live.at("t2").manifest_ref}, std::nullopt),
         ownerTransitionOp(RefOwnerBinding{RefOwnerKind::Precommit, "t3", precommit}, std::nullopt),
         remove_namespace});
    publishRecoverableCkptForSemanticWrapper(*s.backend, s.layout(), kNsA, RefTxnId{1, sequence});
    s.owned.erase(s.live.at("t1").manifest_ref.build_sequence);
    s.owned.erase(s.live.at("t2").manifest_ref.build_sequence);
    s.owned.erase(precommit.build_sequence);
    foldRound(gc);
    const PoolPayloadSums sums = adoptedSums(s);
    EXPECT_EQ(sums, s.oracle());
    EXPECT_EQ(sums.manifests_owned, std::optional<uint64_t>(1)) << "the three owners of the namespace are released";
    EXPECT_EQ(sums.inline_files, std::optional<uint64_t>(1));
}

/// A log whose second body is absent is held whole, so its first add does not count either; it counts once when its body lands.
TEST(CASGCPoolStatistics, ClampedLogContributesNothing)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsB, "keep", {1}, {"k"});
    foldRound(gc);
    const PoolPayloadSums before = adoptedSums(s);

    const ManifestRef first = s.writeSized(kNsA, {2}, {"ab"});
    const ManifestRef second = ref(s.next_sequence++, 1);
    std::vector<RefOp> ops = publishCommittedOps("t1", first);
    const std::vector<RefOp> second_ops = publishCommittedOps("t2", second);
    ops.insert(ops.end(), second_ops.begin(), second_ops.end());
    const uint64_t sequence = appendRefLogSeed(*s.backend, s.layout(), kNsA, std::move(ops));
    publishRecoverableCkptForSemanticWrapper(*s.backend, s.layout(), kNsA, RefTxnId{1, sequence});
    s.owned[first.build_sequence] = {kNsA, first};
    s.owned[second.build_sequence] = {kNsA, second};

    foldRound(gc);
    EXPECT_EQ(adoptedSums(s), before) << "nothing of the held log counts";

    s.writeSized(kNsA, {3}, {"c"}, second);
    foldRound(gc);
    EXPECT_EQ(adoptedSums(s), s.oracle()) << "the log counts once, when its body lands";
}

TEST(CASGCPoolStatistics, AbortedRefFoldingContributesNothing)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "t1", {1}, {"a"});
    foldRound(gc);
    const PoolPayloadSums parent = adoptedSums(s);
    ASSERT_EQ(parent, s.oracle());

    s.publishSized(kNsA, "t2", {2}, {"bc"});
    {
        OperationForTest op(*s.backend);
        (*op).create(s.layout().namespaceStreamPrefix(s.store->namespaceLife(kNsA)) + "_log/not-a-valid-txn-id", "garbage",
                     Retry::once());
    }
    const RoundReport report = foldRound(gc);
    EXPECT_TRUE(report.hasAnomaly(RootNamespace{}, 0));
    EXPECT_EQ(adoptedSums(s), parent);
}

TEST(CASGCPoolStatistics, FreshPoolStartsAtZero)
{
    Scenario s;
    Gc gc(s.store, kGc);
    foldRound(gc);
    PoolPayloadSums zero;
    zero.blobs_referenced = zero.blob_references = zero.blobs_referenced_payload_bytes = zero.blob_references_payload_bytes = 0;
    zero.manifests_owned = zero.manifests_owned_stored_bytes = zero.inline_files = zero.inline_payload_bytes = 0;
    EXPECT_EQ(adoptedSums(s), zero);
}

TEST(CASGCPoolStatistics, PureCarriedShardsStayExact)
{
    constexpr uint64_t shards = 4;
    Scenario s(/*max_defer_rounds=*/0, /*intent_create_budget=*/0, std::make_shared<CountingBackend>(), shards);
    const auto blobInShard = [&](uint64_t shard, uint64_t from)
    {
        uint64_t n = from;
        while (blobShard(blobOf(n), shards) != shard)
            ++n;
        return n;
    };
    Gc gc(s.store, kGc);
    std::vector<uint64_t> first;
    for (uint64_t shard = 0; shard < shards; ++shard)
        first.push_back(blobInShard(shard, 1));
    s.publishSized(kNsA, "t0", first, {"x"});
    foldRound(gc);
    ASSERT_EQ(adoptedSums(s), s.oracle());

    const auto carriedRuns = [&]
    {
        std::vector<RunRef> runs;
        for (const RunRef & run : adoptedSeal(s).blob_target_runs)
            if (run.shard != 2)
                runs.push_back(run);
        return runs;
    };
    std::vector<RunRef> previous = carriedRuns();
    ASSERT_EQ(previous.size(), 3u) << "each carried shard holds a run";

    uint64_t next = 100;
    for (int round = 1; round <= 10; ++round)
    {
        const uint64_t a = blobInShard(2, next);
        const uint64_t b = blobInShard(2, a + 1);
        next = b + 1;
        s.publishSized(kNsA, "t" + std::to_string(round), {a, b}, {});
        if (round > 1)
            s.drop("t" + std::to_string(round - 1));
        foldRound(gc);
        EXPECT_EQ(adoptedSums(s), s.oracle()) << "round " << round;
        EXPECT_EQ(carriedRuns(), previous) << "round " << round;
    }
}

TEST(CASGCPoolStatistics, NewLeaderContinuesFromSeal)
{
    Scenario s;
    Gc first(s.store, kGcA);
    Gc second(s.store, kGcB);
    s.publishSized(kNsA, "t1", {1, 2}, {"a"});
    foldRound(first);
    s.publishSized(kNsB, "t2", {2, 3}, {"bc"});
    foldRound(first);
    ASSERT_EQ(adoptedSums(s), s.oracle());

    EXPECT_FALSE(runRegularRoundReclaiming(second).acquired_lease);
    s.publishSized(kNsA, "t3", {4}, {"def"});
    s.drop("t1");
    stealLease(second);
    ASSERT_EQ(stateOf(*s.backend, s.layout()).lease.owner, kGcB);
    EXPECT_EQ(adoptedSums(s), s.oracle());
}

TEST(CASGCPoolStatistics, OneBlobTwiceInAManifestCountsTwoReferences)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "t1", {5, 5}, {});
    foldRound(gc);
    const PoolPayloadSums sums = adoptedSums(s);
    EXPECT_EQ(sums, s.oracle());
    EXPECT_EQ(sums.blob_references, std::optional<uint64_t>(2));
    EXPECT_EQ(sums.blobs_referenced, std::optional<uint64_t>(1));
    EXPECT_EQ(sums.blob_references_payload_bytes, std::optional<uint64_t>(2 * (kBlobSizeBase + 5)));
    EXPECT_EQ(sums.blobs_referenced_payload_bytes, std::optional<uint64_t>(kBlobSizeBase + 5));
}

TEST(CASGCPoolStatistics, DeferredRoundKeepsTheSums)
{
    Scenario s(/*max_defer_rounds=*/8);
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "t1", {1}, {"a"});
    foldRound(gc);
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    const PoolPayloadSums before = adoptedSums(s);

    ASSERT_TRUE(runRegularRoundReclaiming(gc).deferred);
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()), adopted) << "a deferred round writes no seal";
    EXPECT_EQ(adoptedSums(s), before);

    s.publishSized(kNsA, "t2", {2}, {"bc"});
    bool folded = false;
    for (int round = 0; round < 10 && !folded; ++round)
        folded = !runRegularRoundReclaiming(gc).deferred;
    ASSERT_TRUE(folded);
    EXPECT_NE(adoptedOf(*s.backend, s.layout()), adopted);
    EXPECT_EQ(adoptedSums(s), s.oracle());
}

namespace
{

/// Forces a rebuild round and requires it to commit.
void rebuildRound(Gc & gc)
{
    const RebuildReport report = gc.runRebuildRound(true, {}, nullptr, {});
    ASSERT_TRUE(report.performed) << report.refusal;
}

}

TEST(CASGCPoolStatistics, SealWithoutSumsGivesNullUntilRebuild)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "t1", {1}, {"a"});
    foldRound(gc);
    ASSERT_EQ(adoptedSums(s), s.oracle());

    CasFoldSeal seal = adoptedSeal(s);
    seal.payload_sums = PoolPayloadSums{};
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    putRaw(*s.backend, s.layout().foldSealKey(adopted.generation, adopted.attempt), encodeFoldSeal(seal));

    s.publishSized(kNsA, "t2", {2}, {"bc"});
    foldRound(gc);
    EXPECT_EQ(adoptedSums(s), PoolPayloadSums{}) << "an unknown parent stays unknown";

    rebuildRound(gc);
    EXPECT_EQ(adoptedSums(s), s.oracle()) << "a rebuild makes every figure known";
}

namespace
{

/// The requests of `rounds` folds over a fixed script, as sorted journal entries, with `hook` set on the `Gc`.
std::vector<std::tuple<int, std::vector<String>, String>> requestsOfScript(std::function<void(Gc::StatisticsStepForTest)> hook)
{
    Scenario s;
    Gc gc(s.store, kGc);
    gc.setStatisticsStepHookForTest(std::move(hook));
    s.publishSized(kNsA, "t1", {1, 2}, {"a"});
    s.publishSized(kNsB, "t2", {2, 3}, {"bc"});
    s.backend->clearJournal();
    foldRound(gc);
    s.drop("t1");
    foldRound(gc);
    std::vector<std::tuple<int, std::vector<String>, String>> requests;
    for (const JournalEntry & entry : s.backend->journal())
        requests.emplace_back(static_cast<int>(entry.verb), entry.keys, entry.detail);
    std::sort(requests.begin(), requests.end());
    return requests;
}

}

/// The three sums steps issue no store request: a round whose sums steps fail issues the same requests.
TEST(CASGCPoolStatistics, SealSumsStepsIssueNoStoreRequest)
{
    const auto with_sums = requestsOfScript({});
    const auto without_sums = requestsOfScript([](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums)
            throw std::runtime_error("injected");
    });
    EXPECT_FALSE(with_sums.empty());
    EXPECT_EQ(with_sums, without_sums);
}

TEST(CASGCPoolStatistics, SealSumsFailureEverywhereGivesUnknownAndTheRoundContinues)
{
    Scenario s;
    Gc gc(s.store, kGc);
    gc.setStatisticsStepHookForTest([](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums)
            throw std::runtime_error("injected");
    });
    s.publishSized(kNsA, "t1", {1, 2}, {"a"});
    EXPECT_NO_THROW(foldRound(gc));
    EXPECT_EQ(adoptedSums(s), PoolPayloadSums{});
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()).generation, 1u) << "the round adopted its fold";
}

/// The first sums step of a round is the merge of a log's manifest figures; its failure hides the manifest figures only.
TEST(CASGCPoolStatistics, SealSumsIntakeFailureHidesOnlyTheManifestFigures)
{
    Scenario s;
    Gc gc(s.store, kGc);
    bool failed = false;
    gc.setStatisticsStepHookForTest([&](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums && !std::exchange(failed, true))
            throw std::runtime_error("injected");
    });
    s.publishSized(kNsA, "t1", {1, 2}, {"a"});
    foldRound(gc);
    ASSERT_TRUE(failed);
    const PoolPayloadSums sums = adoptedSums(s);
    const PoolPayloadSums expected = s.oracle();
    EXPECT_EQ(sums.blobs_referenced, expected.blobs_referenced);
    EXPECT_EQ(sums.blob_references, expected.blob_references);
    EXPECT_EQ(sums.blobs_referenced_payload_bytes, expected.blobs_referenced_payload_bytes);
    EXPECT_EQ(sums.blob_references_payload_bytes, expected.blob_references_payload_bytes);
    EXPECT_EQ(sums.manifests_owned, std::nullopt);
    EXPECT_EQ(sums.manifests_owned_stored_bytes, std::nullopt);
    EXPECT_EQ(sums.inline_files, std::nullopt);
    EXPECT_EQ(sums.inline_payload_bytes, std::nullopt);
}

namespace
{

/// The last row of each phase a `Gc` emits.
struct LastPhaseRows
{
    std::map<String, std::map<String, UInt64>> rows;

    GcPhaseSink sink()
    {
        return [this](const GcPhaseRecord & record) { rows[record.phase] = record.metrics; };
    }
    const std::map<String, UInt64> & of(GcPhase phase) const { return rows.at(String(gcPhaseName(phase))); }
};

/// The seal with its sums cleared, as bytes: what two pools must share whatever their sums are.
String sealWithoutSums(Scenario & s)
{
    CasFoldSeal seal = adoptedSeal(s);
    seal.payload_sums = PoolPayloadSums{};
    return encodeFoldSeal(seal);
}

void publishTwoTables(Scenario & s)
{
    s.publishSized(kNsA, "t1", {1, 2}, {"a"});
    s.publishSized(kNsB, "t2", {2, 3}, {"bc"});
}

}

TEST(CASGCPoolStatistics, ForcedThrowInSealSumsKeepsFoldGoing)
{
    Scenario plain;
    Scenario hooked;
    Gc plain_gc(plain.store, kGc);
    Gc hooked_gc(hooked.store, kGc);
    hooked_gc.setStatisticsStepHookForTest([](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums)
            throw std::runtime_error("injected");
    });
    LastPhaseRows rows;
    hooked_gc.setPhaseSink(rows.sink());
    publishTwoTables(plain);
    publishTwoTables(hooked);

    foldRound(plain_gc);
    ScopedLogCapture capture("CasGc", "warning");
    foldRound(hooked_gc);

    EXPECT_EQ(adoptedOf(*hooked.backend, hooked.layout()), adoptedOf(*plain.backend, plain.layout()));
    EXPECT_EQ(sealWithoutSums(hooked), sealWithoutSums(plain)) << "the fold itself is the same";
    EXPECT_EQ(adoptedSums(hooked), PoolPayloadSums{});
    EXPECT_EQ(adoptedSums(plain), plain.oracle());
    EXPECT_EQ(rows.of(GcPhase::WritePoolStatistics).at(GcKey::is_blob_sums_known), 0u);
    EXPECT_EQ(rows.of(GcPhase::WritePoolStatistics).at(GcKey::is_manifest_sums_known), 0u);
    EXPECT_EQ(capture.count("`step_failed`"), 2u) << capture.captured();
}

TEST(CASGCPoolStatistics, StopDuringSealSumsEndsTheRound)
{
    Scenario s;
    s.publishSized(kNsA, "t1", {1}, {"a"});
    Gc gc(s.store, kGc);
    foldRound(gc);
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());

    std::atomic<bool> stopped{false};
    uint64_t failures_reported = 0;
    gc.setStatisticsStepHookForTest([&](Gc::StatisticsStepForTest at)
    {
        if (at == Gc::StatisticsStepForTest::FailureReport)
            ++failures_reported;
        if (at != Gc::StatisticsStepForTest::SealSums)
            return;
        stopped = true;
        throw DB::Exception(DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED, "injected by the test");
    });
    s.publishSized(kNsA, "t2", {2}, {"bc"});
    {
        /// A step that swallowed the stop would report its failure; the later checks end the round either way.
        const auto owner = OwnerScope::background([&stopped]
        {
            if (stopped)
                throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped by the test");
        });
        expectThrowsCode(DB::ErrorCodes::ABORTED, [&] { (void)runRegularRoundReclaiming(gc); });
    }
    gc.setStatisticsStepHookForTest({});
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()), adopted);
    EXPECT_EQ(failures_reported, 0u) << "a stop is not a statistics failure";
}

namespace
{

PoolPayloadSums headSums(const FoldStatsHead & head)
{
    return PoolPayloadSums{
        .blobs_referenced = head.blobs_referenced,
        .blob_references = head.blob_references,
        .blobs_referenced_payload_bytes = head.blobs_referenced_payload_bytes,
        .blob_references_payload_bytes = head.blob_references_payload_bytes,
        .manifests_owned = head.manifests_owned,
        .manifests_owned_stored_bytes = head.manifests_owned_stored_bytes,
        .inline_files = head.inline_files,
        .inline_payload_bytes = head.inline_payload_bytes};
}

}

/// A catalog admitted without room for the sums can produce a seal that fits only without them. The round then
/// writes it without them instead of failing on every attempt, and unknown stays unknown.
TEST(CASGCPoolStatistics, SealOverCapWithSumsIsWrittenWithout)
{
    Scenario with;
    Gc with_gc(with.store, kGc);
    publishTwoTables(with);
    foldRound(with_gc);
    const AdoptedFold with_fold = adoptedOf(*with.backend, with.layout());
    const uint64_t with_sums_bytes = bytesAt(*with.backend, with.layout().foldSealKey(with_fold.generation, with_fold.attempt))->size();
    ASSERT_EQ(adoptedSums(with), with.oracle());

    Scenario capped;
    Gc capped_gc(capped.store, kGc);
    capped_gc.setFoldSealObjectCapForTest(with_sums_bytes - 1);
    LastPhaseRows rows;
    capped_gc.setPhaseSink(rows.sink());
    publishTwoTables(capped);
    ScopedLogCapture capture("CasGc", "warning");
    foldRound(capped_gc);

    EXPECT_EQ(adoptedOf(*capped.backend, capped.layout()), with_fold);
    EXPECT_EQ(adoptedSums(capped), PoolPayloadSums{});
    EXPECT_EQ(sealWithoutSums(capped), sealWithoutSums(with));
    EXPECT_EQ(headSums(adoptedStats(*capped.backend, capped.layout()).head), PoolPayloadSums{}) << "the written object has no sum keys";
    ASSERT_TRUE(capped_gc.poolStatistics().head().has_value());
    EXPECT_EQ(headSums(*capped_gc.poolStatistics().head()), PoolPayloadSums{}) << "the published head carries no sums";
    EXPECT_EQ(rows.of(GcPhase::WritePoolStatistics).at(GcKey::is_blob_sums_known), 0u);
    EXPECT_EQ(rows.of(GcPhase::WritePoolStatistics).at(GcKey::is_manifest_sums_known), 0u);
    EXPECT_EQ(capture.count("`seal_over_cap`"), 2u) << capture.captured();

    /// With room again, the next round has an unknown parent and stays unknown, without a second warning.
    capped_gc.setFoldSealObjectCapForTest(0);
    capped.publishSized(kNsA, "t3", {4}, {"d"});
    foldRound(capped_gc);
    EXPECT_EQ(adoptedSums(capped), PoolPayloadSums{}) << "unknown is sticky";
    EXPECT_EQ(capture.count("`parent_seal_without_sums`"), 0u) << capture.captured();
    EXPECT_EQ(capture.count("are unknown from generation"), 2u) << capture.captured();
}

TEST(CASGCPoolStatistics, UnknownSumsWarnOncePerChange)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "t1", {1}, {"a"});
    foldRound(gc);
    CasFoldSeal seal = adoptedSeal(s);
    seal.payload_sums = PoolPayloadSums{};
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    putRaw(*s.backend, s.layout().foldSealKey(adopted.generation, adopted.attempt), encodeFoldSeal(seal));

    ScopedLogCapture capture("CasGc", "warning");
    s.publishSized(kNsA, "t2", {2}, {"bc"});
    foldRound(gc);
    EXPECT_EQ(capture.count("`parent_seal_without_sums`"), 2u) << capture.captured();
    for (const char * table : {"t3", "t4"})
    {
        s.publishSized(kNsA, table, {3}, {"d"});
        foldRound(gc);
    }
    EXPECT_EQ(capture.count("`parent_seal_without_sums`"), 2u) << capture.captured();
    EXPECT_EQ(capture.count("are unknown from generation"), 2u) << capture.captured();

    /// Another leader restored the figures: this `Gc` did not see it, and the next change to unknown is still reported.
    CasFoldSeal restored = adoptedSeal(s);
    restored.payload_sums = s.oracle();
    const AdoptedFold now = adoptedOf(*s.backend, s.layout());
    putRaw(*s.backend, s.layout().foldSealKey(now.generation, now.attempt), encodeFoldSeal(restored));
    gc.setStatisticsStepHookForTest([](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums)
            throw std::runtime_error("injected");
    });
    s.publishSized(kNsA, "t5", {4}, {"e"});
    foldRound(gc);
    EXPECT_EQ(capture.count("`step_failed`"), 2u) << capture.captured();
}

TEST(CASGCPoolStatistics, UnknownAgainAfterARebuildWarns)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "t1", {1}, {"a"});
    foldRound(gc);
    CasFoldSeal seal = adoptedSeal(s);
    seal.payload_sums = PoolPayloadSums{};
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    putRaw(*s.backend, s.layout().foldSealKey(adopted.generation, adopted.attempt), encodeFoldSeal(seal));
    s.publishSized(kNsA, "t2", {2}, {"bc"});
    foldRound(gc);
    rebuildRound(gc);
    ASSERT_EQ(adoptedSums(s), s.oracle());

    ScopedLogCapture capture("CasGc", "warning");
    gc.setStatisticsStepHookForTest([](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums)
            throw std::runtime_error("injected");
    });
    s.publishSized(kNsA, "t3", {3}, {"d"});
    foldRound(gc);
    EXPECT_EQ(capture.count("`step_failed`"), 2u) << capture.captured();
}

TEST(CASGCPoolStatistics, KnownFlagsAreOneOnAHealthyRound)
{
    Scenario s;
    Gc gc(s.store, kGc);
    LastPhaseRows rows;
    gc.setPhaseSink(rows.sink());
    publishTwoTables(s);
    ScopedLogCapture capture("CasGc", "warning");
    foldRound(gc);
    EXPECT_EQ(rows.of(GcPhase::WritePoolStatistics).at(GcKey::is_blob_sums_known), 1u);
    EXPECT_EQ(rows.of(GcPhase::WritePoolStatistics).at(GcKey::is_manifest_sums_known), 1u);
    EXPECT_EQ(rows.of(GcPhase::ReduceBlobReferences).at(GcKey::retirements_matched), 0u);
    EXPECT_EQ(capture.count("are unknown from generation"), 0u) << capture.captured();
}

namespace
{

/// Owners spread over both shards, with blob 2 shared between two manifests and blob 4 referenced twice by one.
void churnOwners(Scenario & s)
{
    s.publishSized(kNsA, "t1", {1, 2, 4, 4}, {"a", ""});
    s.publishSized(kNsB, "t2", {2, 3, 5}, {"bc"});
    s.addPrecommit(kNsA, "t3", {3, 6, 7}, {"xyz"});
}

}

TEST(CASGCRebuild, RebuildWritesAbsoluteSums)
{
    Scenario s(0, 0, std::make_shared<CountingBackend>(), 2);
    Gc gc(s.store, kGc);
    churnOwners(s);
    gc.setRebuildEdgeBudgetForTest(3);
    rebuildRound(gc);
    EXPECT_EQ(adoptedSums(s), s.oracle());
    EXPECT_TRUE(isBlobSumsKnown(adoptedSums(s)));
    EXPECT_TRUE(isManifestSumsKnown(adoptedSums(s)));
}

TEST(CASGCRebuild, RebuildRestoresKnownSums)
{
    Scenario s;
    Gc gc(s.store, kGc);
    churnOwners(s);
    foldRound(gc);
    CasFoldSeal seal = adoptedSeal(s);
    seal.payload_sums = PoolPayloadSums{};
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    putRaw(*s.backend, s.layout().foldSealKey(adopted.generation, adopted.attempt), encodeFoldSeal(seal));
    s.publishSized(kNsA, "t4", {8}, {"d"});
    foldRound(gc);
    ASSERT_EQ(adoptedSums(s), PoolPayloadSums{});

    ScopedLogCapture capture("CasGc", "information");
    LastPhaseRows rows;
    gc.setPhaseSink(rows.sink());
    rebuildRound(gc);
    EXPECT_EQ(adoptedSums(s), s.oracle());
    EXPECT_EQ(rows.of(GcPhase::WritePoolStatistics).at(GcKey::is_blob_sums_known), 1u);
    EXPECT_EQ(rows.of(GcPhase::WritePoolStatistics).at(GcKey::is_manifest_sums_known), 1u);
    EXPECT_EQ(capture.count("sums of the pool are known again"), 2u) << capture.captured();

    s.publishSized(kNsB, "t5", {9}, {"e"});
    foldRound(gc);
    EXPECT_EQ(adoptedSums(s), s.oracle()) << "the next regular round continues from the rebuilt figures";
}

TEST(CASGCRebuild, RebuildLogsTheDriftOfEachKnownFigure)
{
    Scenario s;
    Gc gc(s.store, kGc);
    churnOwners(s);
    foldRound(gc);
    CasFoldSeal seal = adoptedSeal(s);
    ASSERT_TRUE(seal.payload_sums.blob_references);
    const uint64_t true_references = *seal.payload_sums.blob_references;
    ++*seal.payload_sums.blobs_referenced;
    *seal.payload_sums.blob_references += 5;
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    putRaw(*s.backend, s.layout().foldSealKey(adopted.generation, adopted.attempt), encodeFoldSeal(seal));

    ScopedLogCapture capture("CasGc", "warning");
    rebuildRound(gc);
    EXPECT_EQ(adoptedSums(s), s.oracle());
    EXPECT_EQ(capture.count("CAS GC rebuild: `"), 2u) << capture.captured();
    EXPECT_EQ(capture.count(fmt::format("`blob_references` was {} in the adopted fold seal and is {} after the rebuild over the same ref logs",
                                        true_references + 5, true_references)), 1u) << capture.captured();
    EXPECT_EQ(capture.count("`blobs_referenced` was"), 1u) << capture.captured();
    EXPECT_EQ(capture.count("busy pool"), 0u) << capture.captured();
    EXPECT_EQ(capture.count("sums of the pool are known again"), 0u) << "the figures were known before";
}

TEST(CASGCRebuild, RebuildOfAnUnchangedPoolLogsNoDrift)
{
    Scenario s;
    Gc gc(s.store, kGc);
    churnOwners(s);
    foldRound(gc);
    ASSERT_EQ(adoptedSums(s), s.oracle());
    ScopedLogCapture capture("CasGc", "information");
    rebuildRound(gc);
    EXPECT_EQ(adoptedSums(s), s.oracle());
    EXPECT_EQ(capture.count("CAS GC rebuild: `"), 0u) << capture.captured();
    EXPECT_EQ(capture.count("not compared"), 0u) << capture.captured();
}

/// A part published after the last round is above the adopted cursor, so the rebuilt figures are the adopted seal's,
/// and the rebuild compares them and logs no drift.
TEST(CASGCRebuild, RebuildAfterWritesSinceTheLastRoundComparesAtTheAdoptedCursors)
{
    Scenario s;
    Gc gc(s.store, kGc);
    churnOwners(s);
    foldRound(gc);
    const PoolPayloadSums folded = adoptedSums(s);
    s.publishSized(kNsB, "t9", {10, 11}, {"zz"});
    ScopedLogCapture capture("CasGc", "information");
    rebuildRound(gc);
    EXPECT_EQ(adoptedSums(s), folded);
    EXPECT_EQ(capture.count("not compared"), 0u) << capture.captured();
    EXPECT_EQ(capture.count("CAS GC rebuild: `"), 0u) << capture.captured();
}

TEST(CASGCRebuild, RebuildAfterALostStateLogsNoDrift)
{
    Scenario s;
    Gc gc(s.store, kGc);
    churnOwners(s);
    foldRound(gc);
    CasFoldSeal seal = adoptedSeal(s);
    ASSERT_TRUE(seal.payload_sums.blob_references);
    *seal.payload_sums.blob_references += 5;
    const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
    putRaw(*s.backend, s.layout().foldSealKey(adopted.generation, adopted.attempt), encodeFoldSeal(seal));
    {
        OperationForTest op(*s.backend);
        const auto state = (*op).read(s.layout().gcStateKey(), Retry::standard());
        ASSERT_TRUE(state.has_value());
        ASSERT_EQ((*op).remove(s.layout().gcStateKey(), state->etag, Retry::once()), Removal::Removed);
    }

    Gc fresh(s.store, hexToU128("00000000000000000000000000000003"));
    ScopedLogCapture capture("CasGc", "information");
    rebuildRound(fresh);
    EXPECT_EQ(adoptedSums(s), s.oracle());
    EXPECT_EQ(capture.count("CAS GC rebuild: `"), 0u) << capture.captured();
    EXPECT_EQ(capture.count("not compared"), 0u) << capture.captured();
}

TEST(CASGCRebuild, SumsStepsFailingLeaveTheRebuildCommittedWithUnknownFigures)
{
    Scenario plain;
    Scenario hooked;
    Gc plain_gc(plain.store, kGc);
    Gc hooked_gc(hooked.store, kGc);
    hooked_gc.setStatisticsStepHookForTest([](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums)
            throw std::runtime_error("injected");
    });
    churnOwners(plain);
    churnOwners(hooked);
    ScopedLogCapture capture("CasGc", "warning");
    rebuildRound(plain_gc);
    rebuildRound(hooked_gc);
    EXPECT_EQ(adoptedOf(*hooked.backend, hooked.layout()), adoptedOf(*plain.backend, plain.layout()));
    EXPECT_EQ(sealWithoutSums(hooked), sealWithoutSums(plain));
    EXPECT_EQ(adoptedSums(plain), plain.oracle());
    EXPECT_EQ(adoptedSums(hooked), PoolPayloadSums{});
    EXPECT_EQ(capture.count("`step_failed`"), 2u) << capture.captured();
}

TEST(CASGCRebuild, SumsStepsIssueNoStoreRequest)
{
    const auto requests = [](bool fail_sums)
    {
        Scenario s(0, 0, std::make_shared<CountingBackend>(), 2);
        Gc gc(s.store, kGc);
        gc.setRebuildEdgeBudgetForTest(3);
        if (fail_sums)
            gc.setStatisticsStepHookForTest([](Gc::StatisticsStepForTest step)
            {
                if (step == Gc::StatisticsStepForTest::SealSums)
                    throw std::runtime_error("injected");
            });
        churnOwners(s);
        s.backend->clearJournal();
        rebuildRound(gc);
        std::vector<std::tuple<int, std::vector<String>, String>> journal;
        for (const JournalEntry & entry : s.backend->journal())
            journal.emplace_back(static_cast<int>(entry.verb), entry.keys, entry.detail);
        std::sort(journal.begin(), journal.end());
        return journal;
    };
    const auto with_sums = requests(false);
    const auto without_sums = requests(true);
    ASSERT_FALSE(with_sums.empty());
    EXPECT_EQ(with_sums, without_sums);
    std::cout << "[rebuild requests] " << with_sums.size() << std::endl;
}

TEST(CASGCRebuild, RebuildSealOverCapIsWrittenWithoutSums)
{
    Scenario with;
    Gc with_gc(with.store, kGc);
    churnOwners(with);
    rebuildRound(with_gc);
    const AdoptedFold with_fold = adoptedOf(*with.backend, with.layout());
    const uint64_t with_sums_bytes = bytesAt(*with.backend, with.layout().foldSealKey(with_fold.generation, with_fold.attempt))->size();
    ASSERT_EQ(adoptedSums(with), with.oracle());

    Scenario capped;
    Gc capped_gc(capped.store, kGc);
    capped_gc.setFoldSealObjectCapForTest(with_sums_bytes - 1);
    churnOwners(capped);
    ScopedLogCapture capture("CasGc", "warning");
    rebuildRound(capped_gc);
    EXPECT_EQ(adoptedSums(capped), PoolPayloadSums{});
    EXPECT_EQ(sealWithoutSums(capped), sealWithoutSums(with));
    EXPECT_EQ(headSums(adoptedStats(*capped.backend, capped.layout()).head), PoolPayloadSums{}) << "the written object has no sum keys";
    ASSERT_TRUE(capped_gc.poolStatistics().head().has_value());
    EXPECT_EQ(headSums(*capped_gc.poolStatistics().head()), PoolPayloadSums{}) << "the published head carries no sums";
    EXPECT_EQ(capture.count("`seal_over_cap`"), 2u) << capture.captured();
}

TEST(CASGCRebuild, TwoRebuildsOfIdenticalPoolsWriteTheSameSeal)
{
    const auto sealOf = []
    {
        Scenario s(0, 0, std::make_shared<CountingBackend>(), 2);
        Gc gc(s.store, kGc);
        gc.setRebuildEdgeBudgetForTest(3);
        churnOwners(s);
        rebuildRound(gc);
        const AdoptedFold fold = adoptedOf(*s.backend, s.layout());
        return *bytesAt(*s.backend, s.layout().foldSealKey(fold.generation, fold.attempt));
    };
    EXPECT_EQ(sealOf(), sealOf());
}

namespace
{

/// The metrics `poolStatisticsMetrics` shows for `head`, by name.
std::map<String, double> sumsMetricsOf(const FoldStatsHead & head)
{
    std::map<String, double> shown;
    for (const DiskMetric & metric : poolStatisticsMetrics(head, head.written_at_ms))
        shown[metric.name] = metric.value;
    return shown;
}

const std::pair<const char *, std::optional<uint64_t> PoolPayloadSums::*> kSumMetrics[] = {
    {"CASPoolBlobsReferenced", &PoolPayloadSums::blobs_referenced},
    {"CASPoolBlobReferences", &PoolPayloadSums::blob_references},
    {"CASPoolBlobsReferencedPayloadBytes", &PoolPayloadSums::blobs_referenced_payload_bytes},
    {"CASPoolBlobReferencesPayloadBytes", &PoolPayloadSums::blob_references_payload_bytes},
    {"CASPoolManifestsOwned", &PoolPayloadSums::manifests_owned},
    {"CASPoolManifestsOwnedStoredBytes", &PoolPayloadSums::manifests_owned_stored_bytes},
    {"CASPoolInlineFiles", &PoolPayloadSums::inline_files},
    {"CASPoolInlinePayloadBytes", &PoolPayloadSums::inline_payload_bytes},
};

}

TEST(CASGCPoolStatistics, HeadShowsTheSealFigures)
{
    Scenario s;
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "t1", {1, 2}, {"abc"});
    foldRound(gc);

    const PoolPayloadSums sealed = adoptedSums(s);
    ASSERT_EQ(sealed, s.oracle());
    EXPECT_EQ(headSums(adoptedStats(*s.backend, s.layout()).head), sealed) << "the written object";
    const auto shown = gc.poolStatistics().head();
    ASSERT_TRUE(shown.has_value());
    EXPECT_EQ(headSums(*shown), sealed) << "the head this server shows";

    const auto metrics = sumsMetricsOf(*shown);
    for (const auto & [name, member] : kSumMetrics)
    {
        ASSERT_TRUE((sealed.*member).has_value()) << name;
        ASSERT_TRUE(metrics.contains(name)) << name;
        EXPECT_EQ(metrics.at(name), static_cast<double>(*(sealed.*member))) << name;
    }
}

/// A known zero is published as 0 and an unknown figure is not published at all.
TEST(CASGCPoolStatistics, UnknownSealFiguresAreNotPublishedAndZerosAre)
{
    Scenario known;
    Gc known_gc(known.store, kGc);
    known.publishSized(kNsA, "t1", {1}, {});
    foldRound(known_gc);
    const auto known_metrics = sumsMetricsOf(*known_gc.poolStatistics().head());
    EXPECT_EQ(known_metrics.at("CASPoolInlineFiles"), 0.0) << "a known zero";
    EXPECT_EQ(known_metrics.at("CASPoolInlinePayloadBytes"), 0.0);

    Scenario unknown;
    Gc unknown_gc(unknown.store, kGc);
    unknown_gc.setStatisticsStepHookForTest([](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums)
            throw std::runtime_error("injected");
    });
    unknown.publishSized(kNsA, "t1", {1}, {});
    foldRound(unknown_gc);
    const auto head = unknown_gc.poolStatistics().head();
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(headSums(*head), PoolPayloadSums{});
    EXPECT_EQ(headSums(adoptedStats(*unknown.backend, unknown.layout()).head), PoolPayloadSums{});
    const auto unknown_metrics = sumsMetricsOf(*head);
    for (const auto & [name, member] : kSumMetrics)
        EXPECT_FALSE(unknown_metrics.contains(name)) << name;
    EXPECT_TRUE(unknown_metrics.contains("CASPoolNamespacesLive")) << "the other figures stay";

    /// Only the manifest group fails: the blob figures stay published.
    Scenario mixed;
    Gc mixed_gc(mixed.store, kGc);
    bool failed = false;
    mixed_gc.setStatisticsStepHookForTest([&](Gc::StatisticsStepForTest step)
    {
        if (step == Gc::StatisticsStepForTest::SealSums && !std::exchange(failed, true))
            throw std::runtime_error("injected");
    });
    mixed.publishSized(kNsA, "t1", {1}, {"a"});
    foldRound(mixed_gc);
    const auto mixed_metrics = sumsMetricsOf(*mixed_gc.poolStatistics().head());
    EXPECT_TRUE(mixed_metrics.contains("CASPoolBlobReferencesPayloadBytes"));
    EXPECT_FALSE(mixed_metrics.contains("CASPoolManifestsOwned"));
    EXPECT_FALSE(mixed_metrics.contains("CASPoolInlineFiles"));
}

namespace
{

/// A pool history driven by the test, with its own record of every owner so the expected figures never come from the
/// code under test.
class Churn
{
public:
    Scenario s;
    std::unique_ptr<Gc> gc;
    UInt128 leader = kGcA;

    Churn(uint64_t shards, uint64_t edge_budget)
        : s(0, 0, std::make_shared<CountingBackend>(), shards)
        , rebuild_edge_budget(edge_budget)
        , shard_count(shards)
    {
        startGc();
    }

    struct Precommit
    {
        RootNamespace ns;
        ManifestRef manifest_ref;
        std::vector<uint64_t> blobs;
    };

    String add(const RootNamespace & ns, std::vector<uint64_t> blobs, const std::vector<String> & inline_files)
    {
        const String table = "t" + std::to_string(next_table++);
        s.publishSized(ns, table, std::move(blobs), inline_files);
        return table;
    }

    void drop(const String & table) { s.drop(table); }

    String addPrecommit(const RootNamespace & ns, std::vector<uint64_t> blobs, const std::vector<String> & inline_files)
    {
        const String table = "t" + std::to_string(next_table++);
        const ManifestRef manifest_ref = s.addPrecommit(ns, table, blobs, inline_files);
        precommits[table] = Precommit{ns, manifest_ref, std::move(blobs)};
        return table;
    }

    void promote(const String & table)
    {
        const Precommit precommit = precommits.at(table);
        s.promote(precommit.ns, table, precommit.manifest_ref);
        s.live[table] = TestManifest{.ns = precommit.ns, .table = table, .manifest_ref = precommit.manifest_ref, .blobs = precommit.blobs};
        precommits.erase(table);
    }

    void removePrecommit(const String & table)
    {
        const Precommit precommit = precommits.at(table);
        s.removePrecommit(precommit.ns, table, precommit.manifest_ref);
        precommits.erase(table);
    }

    String rename(const String & from)
    {
        const String to = "t" + std::to_string(next_table++);
        TestManifest moved = s.live.at(from);
        s.moveCommitted(moved.ns, from, to, moved.manifest_ref);
        moved.table = to;
        s.live.erase(from);
        s.live[to] = std::move(moved);
        return to;
    }

    /// One log removes the namespace together with every owner in it.
    void removeNamespace(const RootNamespace & ns)
    {
        std::vector<RefOp> ops;
        std::vector<String> committed;
        std::vector<String> precommitted;
        for (const auto & [table, manifest] : s.live)
            if (manifest.ns == ns)
            {
                ops.push_back(ownerTransitionOp(RefOwnerBinding{RefOwnerKind::Committed, table, manifest.manifest_ref}, std::nullopt));
                committed.push_back(table);
            }
        for (const auto & [table, precommit] : precommits)
            if (precommit.ns == ns)
            {
                ops.push_back(ownerTransitionOp(RefOwnerBinding{RefOwnerKind::Precommit, table, precommit.manifest_ref}, std::nullopt));
                precommitted.push_back(table);
            }
        RefOp remove_namespace;
        remove_namespace.kind = RefOpKind::RemoveNamespace;
        ops.push_back(remove_namespace);
        const uint64_t sequence = appendRefLogSeed(*s.backend, s.layout(), ns, ops);
        publishRecoverableCkptForSemanticWrapper(*s.backend, s.layout(), ns, RefTxnId{1, sequence});
        for (const String & table : committed)
        {
            s.owned.erase(s.live.at(table).manifest_ref.build_sequence);
            s.live.erase(table);
        }
        for (const String & table : precommitted)
        {
            s.owned.erase(precommits.at(table).manifest_ref.build_sequence);
            precommits.erase(table);
        }
    }

    /// A new `Pool` and `Gc` over the same store, as after a server restart.
    void restart()
    {
        gc.reset();
        s.store.reset();
        s.store = openStatsPool(s.backend, "test", 0, 0, shard_count);
        startGc();
    }

    /// A second `Gc`, with the other identity, steals the lease from the idle first one.
    void takeover()
    {
        const UInt128 next = leader == kGcA ? kGcB : kGcA;
        auto second = std::make_unique<Gc>(s.store, next);
        EXPECT_FALSE(runRegularRoundReclaiming(*second).acquired_lease);
        stealLease(*second);
        gc = std::move(second);
        leader = next;
        gc->setRebuildEdgeBudgetForTest(rebuild_edge_budget);
    }

    RoundReport fold()
    {
        has_folded = true;
        return foldRound(*gc);
    }

    /// The adopted sums equal both independent counts and every figure is known. The written statistics object and
    /// the head this leader shows carry the same figures.
    void expectEqualsOracles(const String & when)
    {
        const PoolPayloadSums adopted = adoptedSums(s);
        EXPECT_EQ(adopted, s.modelOracle()) << when;
        EXPECT_EQ(adopted, s.oracle()) << when;
        EXPECT_TRUE(isBlobSumsKnown(adopted)) << when;
        EXPECT_TRUE(isManifestSumsKnown(adopted)) << when;
        EXPECT_EQ(headSums(adoptedStats(*s.backend, s.layout()).head), adopted) << when << ": the written statistics";
        const auto shown = gc->poolStatistics().head();
        ASSERT_TRUE(shown.has_value()) << when << ": no head is shown";
        EXPECT_EQ(headSums(*shown), adopted) << when << ": the head this leader shows";
    }

    std::map<String, Precommit> precommits;
    uint64_t next_table = 0;
    /// A takeover needs an incumbent lease holder, so only after the first round.
    bool has_folded = false;

private:
    void startGc()
    {
        gc = std::make_unique<Gc>(s.store, leader);
        gc->setRebuildEdgeBudgetForTest(rebuild_edge_budget);
    }

    uint64_t rebuild_edge_budget;
    uint64_t shard_count;
};

RootNamespace churnNamespace(uint64_t index)
{
    return RootNamespace{fmt::format("00/{:02x}@cas@", 0xa0 + index)};
}

/// Every kind of change the fold sees, on four shards, with several folds between them.
void scriptedHistory(Churn & h)
{
    const RootNamespace a = churnNamespace(0);
    const RootNamespace b = churnNamespace(1);
    const RootNamespace c = churnNamespace(2);

    /// Inserts, with an empty inline file and one blob used twice in one manifest.
    const String t1 = h.add(a, {1, 2, 3, 3}, {"abc", ""});
    const String t2 = h.add(a, {4, 5}, {});
    const String t3 = h.add(b, {2, 6, 7}, {"xy"});
    h.fold();
    h.expectEqualsOracles("inserts");

    /// A round that touches blobs of one shard only: the other shards are carried with their figures unchanged.
    const FoldStats before_one_shard = adoptedStats(*h.s.backend, h.s.layout());
    h.add(b, {8, 12}, {});
    h.fold();
    h.expectEqualsOracles("one shard changes");
    const FoldStats after_one_shard = adoptedStats(*h.s.backend, h.s.layout());
    ASSERT_EQ(before_one_shard.shards.size(), 4u);
    ASSERT_EQ(after_one_shard.shards.size(), 4u);
    EXPECT_NE(after_one_shard.shards[0], before_one_shard.shards[0]);
    for (size_t shard = 1; shard < 4; ++shard)
        EXPECT_EQ(after_one_shard.shards[shard], before_one_shard.shards[shard]) << "shard " << shard;

    /// A merge: the new part references blobs of both sources, then both sources go.
    h.add(a, {1, 2, 4, 5}, {"merged"});
    h.fold();
    h.expectEqualsOracles("merge result added");
    h.drop(t1);
    h.drop(t2);
    h.fold();
    h.expectEqualsOracles("merge sources dropped");

    /// Blob 9 is shared by four manifests and loses them one per round.
    std::vector<String> sharers;
    for (int i = 0; i < 4; ++i)
        sharers.push_back(h.add(i % 2 ? a : b, {9, 10 + static_cast<uint64_t>(i)}, {}));
    h.fold();
    h.expectEqualsOracles("shared blob added");
    for (size_t i = 0; i < sharers.size(); ++i)
    {
        h.drop(sharers[i]);
        h.fold();
        h.expectEqualsOracles("shared blob loses reference " + std::to_string(i));
    }

    /// Its count reached zero and the blob is referenced again.
    h.fold();
    h.add(c, {9, 14}, {"again"});
    h.fold();
    h.expectEqualsOracles("blob referenced again after zero");

    /// Precommit adds, a promotion, a precommit that never commits, and a rename.
    const String p1 = h.addPrecommit(c, {15, 16}, {"p"});
    const String p2 = h.addPrecommit(c, {16, 17}, {});
    h.fold();
    h.expectEqualsOracles("precommit adds");
    h.promote(p1);
    h.removePrecommit(p2);
    h.fold();
    h.expectEqualsOracles("promote and precommit removal");
    const String renamed = h.rename(t3);
    h.fold();
    h.expectEqualsOracles("rename");

    /// A restart, then a takeover, each between rounds that change the pool.
    h.restart();
    h.add(a, {18, 19, 20}, {"r"});
    h.fold();
    h.expectEqualsOracles("after restart");
    h.takeover();
    h.drop(renamed);
    h.add(b, {21}, {"t"});
    h.fold();
    h.expectEqualsOracles("after takeover");

    /// A namespace goes with its owners, one of them a precommit.
    h.addPrecommit(c, {22, 23}, {"q"});
    h.fold();
    h.removeNamespace(c);
    h.fold();
    h.expectEqualsOracles("namespace removed");
    h.fold();
    h.expectEqualsOracles("quiet round");

    /// A precommit is live when the history ends, so a rebuild counts one.
    const PoolPayloadSums without = adoptedSums(h.s);
    h.addPrecommit(a, {24, 25}, {"live"});
    h.fold();
    h.expectEqualsOracles("live precommit");
    const PoolPayloadSums with = adoptedSums(h.s);
    EXPECT_EQ(with.blob_references, *without.blob_references + 2);
    EXPECT_EQ(with.blobs_referenced, *without.blobs_referenced + 2);
    EXPECT_EQ(with.blob_references_payload_bytes, *without.blob_references_payload_bytes + 2 * kBlobSizeBase + 24 + 25);
    EXPECT_EQ(with.blobs_referenced_payload_bytes, *without.blobs_referenced_payload_bytes + 2 * kBlobSizeBase + 24 + 25);
    EXPECT_EQ(with.manifests_owned, *without.manifests_owned + 1);
    EXPECT_EQ(with.inline_files, *without.inline_files + 1);
    EXPECT_EQ(with.inline_payload_bytes, *without.inline_payload_bytes + 4);
}

/// What a rebuild logged about drift, and whether it compared at all.
struct RebuildLog
{
    size_t drift_lines = 0;
    size_t not_compared = 0;
    String text;
};

RebuildLog rebuildAndLog(Churn & h)
{
    ScopedLogCapture capture("CasGc", "information");
    rebuildRound(*h.gc);
    return RebuildLog{capture.count("CAS GC rebuild: `"), capture.count("not compared"), capture.captured()};
}

}

TEST(CASGCRebuild, ModelOracleAgreesWithTheDecodedOne)
{
    Scenario s;
    s.publishSized(kNsA, "t1", {1, 2, 2}, {"abc", ""});
    s.addPrecommit(kNsB, "t2", {2, 3}, {"x"});
    EXPECT_EQ(s.modelOracle(), s.oracle());
    EXPECT_EQ(s.modelOracle().blob_references, std::optional<uint64_t>(5));
    EXPECT_EQ(s.modelOracle().blobs_referenced, std::optional<uint64_t>(3));
    EXPECT_EQ(s.modelOracle().inline_files, std::optional<uint64_t>(3));
    EXPECT_EQ(s.modelOracle().inline_payload_bytes, std::optional<uint64_t>(4));
}

TEST(CASGCRebuild, RebuildEqualsIncrementalAfterChurn)
{
    Churn h(4, 5);
    scriptedHistory(h);
    const PoolPayloadSums incremental = adoptedSums(h.s);
    ASSERT_EQ(incremental, h.s.modelOracle());
    for (const auto & figure : {incremental.blobs_referenced, incremental.blob_references, incremental.blobs_referenced_payload_bytes,
                                incremental.blob_references_payload_bytes, incremental.manifests_owned,
                                incremental.manifests_owned_stored_bytes, incremental.inline_files, incremental.inline_payload_bytes})
    {
        ASSERT_TRUE(figure.has_value());
        EXPECT_GT(*figure, 0u) << "the pool holds data, so no figure is zero";
    }

    const RebuildLog log = rebuildAndLog(h);
    EXPECT_EQ(adoptedSums(h.s), incremental);
    EXPECT_EQ(adoptedSums(h.s), h.s.modelOracle());
    EXPECT_EQ(log.not_compared, 0u) << "the rebuild logged no `not compared` line: " << log.text;
    EXPECT_EQ(log.drift_lines, 0u) << log.text;

    /// The regular rounds go on from the rebuilt figures.
    h.add(churnNamespace(0), {30, 31}, {"z"});
    h.fold();
    h.expectEqualsOracles("round after the rebuild");
}

/// Control: the comparison is not vacuous when a figure of the adopted seal is wrong.
TEST(CASGCRebuild, TamperedManifestFigureIsReportedAndRepairedAfterChurn)
{
    Churn h(4, 5);
    scriptedHistory(h);
    CasFoldSeal seal = adoptedSeal(h.s);
    ASSERT_TRUE(seal.payload_sums.inline_payload_bytes);
    const uint64_t true_bytes = *seal.payload_sums.inline_payload_bytes;
    *seal.payload_sums.inline_payload_bytes += 3;
    const AdoptedFold adopted = adoptedOf(*h.s.backend, h.s.layout());
    putRaw(*h.s.backend, h.s.layout().foldSealKey(adopted.generation, adopted.attempt), encodeFoldSeal(seal));

    ScopedLogCapture capture("CasGc", "warning");
    rebuildRound(*h.gc);
    EXPECT_EQ(capture.count("CAS GC rebuild: `"), 1u) << capture.captured();
    EXPECT_EQ(capture.count(fmt::format("`inline_payload_bytes` was {} in the adopted fold seal and is {} after the rebuild",
                                        true_bytes + 3, true_bytes)), 1u) << capture.captured();
    EXPECT_EQ(adoptedSums(h.s), h.s.modelOracle());
}

/// Control: a figure that became unknown stays unknown through rounds of churn, and only a rebuild restores it.
TEST(CASGCRebuild, UnknownSumsAfterChurnStayUnknownUntilARebuild)
{
    Churn h(4, 5);
    scriptedHistory(h);
    CasFoldSeal seal = adoptedSeal(h.s);
    seal.payload_sums = PoolPayloadSums{};
    const AdoptedFold adopted = adoptedOf(*h.s.backend, h.s.layout());
    putRaw(*h.s.backend, h.s.layout().foldSealKey(adopted.generation, adopted.attempt), encodeFoldSeal(seal));

    for (int round = 0; round < 4; ++round)
    {
        const String t = h.add(churnNamespace(0), {40 + static_cast<uint64_t>(round)}, {"u"});
        h.fold();
        if (round % 2)
            h.drop(t);
        h.fold();
        EXPECT_EQ(adoptedSums(h.s), PoolPayloadSums{}) << "round " << round;
        const auto head = h.gc->poolStatistics().head();
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(headSums(*head), PoolPayloadSums{}) << "published as unknown, round " << round;
    }
    h.restart();
    h.add(churnNamespace(1), {50}, {"v"});
    h.fold();
    EXPECT_EQ(adoptedSums(h.s), PoolPayloadSums{}) << "a restart does not make them known";

    rebuildRound(*h.gc);
    h.expectEqualsOracles("after the rebuild");
    const auto head = h.gc->poolStatistics().head();
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(headSums(*head), h.s.modelOracle());
}

/// A seeded random history: after every fold the adopted figures equal the independent count, and a rebuild at the end
/// gives the same figures. `CAS_SUMS_SEED` replays another history.
TEST(CASGCRebuild, RandomHistoryRebuildEqualsIncremental)
{
    uint64_t seed = 20261215;
    if (const char * from_env = std::getenv("CAS_SUMS_SEED"))
        seed = std::strtoull(from_env, nullptr, 10);
    std::cout << "[random history seed] " << seed << std::endl;
    std::mt19937_64 rng(seed);
    const auto below = [&](uint64_t n) { return static_cast<uint64_t>(rng() % n); };

    constexpr uint64_t namespace_count = 5;
    Churn h(4, 5);
    uint64_t removed_namespaces = 0;
    std::vector<String> history;
    const auto record = [&](const String & name) { history.push_back(name); return name; };
    const auto liveTables = [&]
    {
        std::vector<String> tables;
        for (const auto & [table, manifest] : h.s.live)
            tables.push_back(table);
        return tables;
    };
    const auto blobs = [&]
    {
        std::vector<uint64_t> out;
        const uint64_t count = 1 + below(5);
        for (uint64_t i = 0; i < count; ++i)
            out.push_back(1 + below(24));
        return out;
    };
    const auto inlineFiles = [&]
    {
        std::vector<String> out;
        const uint64_t count = below(3);
        for (uint64_t i = 0; i < count; ++i)
            out.emplace_back(below(5), 'x');
        return out;
    };
    const auto activeNamespace = [&] { return churnNamespace(removed_namespaces + below(namespace_count - removed_namespaces)); };

    /// Every seed meets a namespace removal, a restart and a takeover at these positions, whatever else it draws.
    constexpr int operations = 300;
    constexpr int forced_namespace_removal_at = 60;
    constexpr int forced_restart_at = 120;
    constexpr int forced_takeover_at = 180;
    for (int op = 0; op < operations; ++op)
    {
        String executed = "none";
        if (op == forced_namespace_removal_at && removed_namespaces + 1 < namespace_count)
        {
            executed = record("remove namespace");
            h.removeNamespace(churnNamespace(removed_namespaces));
            ++removed_namespaces;
        }
        const uint64_t kind = below(16);
        const std::vector<String> tables = liveTables();
        if (kind < 4)
        {
            executed = record("add");
            h.add(activeNamespace(), blobs(), inlineFiles());
        }
        else if (kind < 6 && !tables.empty())
        {
            executed = record("drop");
            h.drop(tables[below(tables.size())]);
        }
        else if (kind < 8 && tables.size() >= 2)
        {
            executed = record("merge");
            const String first = tables[below(tables.size())];
            const String second = tables[below(tables.size())];
            std::vector<uint64_t> merged = h.s.live.at(first).blobs;
            const std::vector<uint64_t> more = h.s.live.at(second).blobs;
            merged.insert(merged.end(), more.begin(), more.end());
            const RootNamespace ns = h.s.live.at(first).ns;
            h.add(ns, merged, inlineFiles());
            if (below(2))
                h.fold();
            h.drop(first);
            if (second != first)
                h.drop(second);
        }
        else if (kind < 10)
        {
            executed = record("precommit");
            h.addPrecommit(activeNamespace(), blobs(), inlineFiles());
        }
        else if (kind < 11 && !h.precommits.empty())
        {
            executed = record("promote");
            h.promote(h.precommits.begin()->first);
        }
        else if (kind < 12 && !h.precommits.empty())
        {
            executed = record("remove precommit");
            h.removePrecommit(std::prev(h.precommits.end())->first);
        }
        else if (kind < 14 && !tables.empty())
        {
            executed = record("rename");
            h.rename(tables[below(tables.size())]);
        }
        else if (kind < 15 && removed_namespaces + 1 < namespace_count && below(8) == 0)
        {
            executed = record("remove namespace");
            h.removeNamespace(churnNamespace(removed_namespaces));
            ++removed_namespaces;
        }

        const bool restart_now = op == forced_restart_at;
        const bool takeover_now = op == forced_takeover_at;
        const bool fold_now = restart_now || takeover_now || below(3) == 0;
        const bool random_restart = fold_now && !restart_now && !takeover_now && below(12) == 0;
        const bool random_takeover = fold_now && !restart_now && !takeover_now && !random_restart && h.has_folded && below(12) == 0;
        SCOPED_TRACE(
            "seed " + std::to_string(seed) + ", operation " + std::to_string(op) + ", executed " + executed
            + (fold_now ? ", then " + String(restart_now || random_restart ? "restart, " : "")
                    + String(takeover_now || random_takeover ? "takeover, " : "") + "fold"
                        : ", no fold"));
        if (!fold_now)
            continue;
        if (restart_now || random_restart)
        {
            record("restart");
            h.restart();
        }
        else if (takeover_now || random_takeover)
        {
            EXPECT_TRUE(h.has_folded) << "a takeover needs an incumbent";
            record("takeover");
            h.takeover();
        }
        record("fold");
        h.fold();
        h.expectEqualsOracles("operation " + std::to_string(op));
        if (::testing::Test::HasFailure())
            break;
    }

    h.fold();
    h.fold();
    h.expectEqualsOracles("end");
    const PoolPayloadSums incremental = adoptedSums(h.s);
    const RebuildLog log = rebuildAndLog(h);
    EXPECT_EQ(adoptedSums(h.s), incremental) << "seed " << seed;
    EXPECT_EQ(adoptedSums(h.s), h.s.modelOracle()) << "seed " << seed;
    EXPECT_EQ(log.not_compared, 0u) << log.text;
    EXPECT_EQ(log.drift_lines, 0u) << log.text;

    std::map<String, size_t> kinds;
    for (const String & entry : history)
        ++kinds[entry];
    std::cout << "[random history ops]";
    for (const auto & [name, count] : kinds)
        std::cout << " " << name << "=" << count;
    std::cout << std::endl;
    EXPECT_GE(kinds["fold"], 30u) << "the history must fold often enough to compare";
    for (const char * name : {"add", "drop", "merge", "precommit", "promote", "remove precommit", "rename", "remove namespace", "restart", "takeover"})
        EXPECT_GT(kinds[name], 0u) << name << " never happened";
}

namespace
{

/// The keys of generations the prune should have taken: at or below the retention floor of the adopted fold and not
/// named by a run of its seal.
std::vector<String> prunableGenerationKeys(Scenario & s)
{
    const GcState state = stateOf(*s.backend, s.layout());
    const uint64_t keep = std::max<uint64_t>(s.store->poolConfig().gc_snapshot_generations_to_keep, 2);
    if (state.snap_generation <= keep)
        return {};
    std::set<uint64_t> referenced;
    for (const RunRef & run : adoptedSeal(s).blob_target_runs)
        referenced.insert(run.key_generation);
    const String top = "p/gc/gen/";
    std::vector<String> keys;
    for (const String & key : generationKeys(*s.backend))
    {
        const uint64_t generation = std::stoull(key.substr(top.size(), key.find('/', top.size()) - top.size()));
        if (generation <= state.snap_generation - keep && !referenced.contains(generation))
            keys.push_back(key);
    }
    return keys;
}

}

/// A rebuild moves every run to its own generation. A generation the prune passed while a run of the replaced baseline
/// still lived in it is pruned once it ages out, after each of several rebuilds.
TEST(CASGCPoolStatistics, RebuildLeavesNoPrunedPastGenerationBehind)
{
    Scenario s;
    const std::vector<uint64_t> zero = blobsInShard(0, 40);
    const std::vector<uint64_t> one = blobsInShard(1, 4);
    Gc gc(s.store, kGc);
    size_t next_zero = 0;
    for (uint64_t cycle = 0; cycle < 3; ++cycle)
    {
        SCOPED_TRACE(fmt::format("cycle {}", cycle));
        /// Shard 1 changes once, then its run is carried while shard 0 folds until the prune passes its generation.
        s.publish(kNsB, "carried" + std::to_string(cycle), {one[cycle]});
        foldRound(gc);
        const uint64_t carried = adoptedOf(*s.backend, s.layout()).generation;
        for (size_t i = 0; i < 6; ++i)
        {
            s.publish(kNsA, "z" + std::to_string(next_zero), {zero[next_zero]});
            ++next_zero;
            foldRound(gc);
        }
        ASSERT_GE(stateOf(*s.backend, s.layout()).snap_pruned_through, carried) << "the prune passed the carried run";

        const RebuildReport rebuilt = gc.runRebuildRound(/*force=*/true, {}, nullptr, {});
        ASSERT_TRUE(rebuilt.performed) << rebuilt.refusal;
        for (size_t i = 0; i < 4; ++i)
        {
            s.publish(kNsA, "z" + std::to_string(next_zero), {zero[next_zero]});
            ++next_zero;
            foldRound(gc);
        }
        EXPECT_EQ(prunableGenerationKeys(s), std::vector<String>{});
        expectReferencedAsCounted(adoptedStats(*s.backend, s.layout()), s);
    }
}

/// A round that fails after its seal, its statistics object and its deletes, then a rebuild: the rebuilt sums equal the
/// adopted seal's, as the failed round's changes lie above its cursors, and no drift is logged against the attempt
/// nobody adopted. The next fold equals the oracle. The failed round deletes a blob condemned by the fold before it.
TEST(CASGCRebuild, RebuildAfterAFailedRoundWithPartialOutputEqualsTheAdoptedSeal)
{
    Scenario s;
    Gc gc(s.store, kGc);
    churnOwners(s);
    s.publishSized(kNsB, "doomed", {30}, {});
    foldRound(gc);
    s.drop("doomed");
    foldRound(gc);
    const String doomed_blob = s.layout().blobKey(blobOf(30));
    ASSERT_TRUE(bytesAt(*s.backend, doomed_blob).has_value());
    const PoolPayloadSums folded = adoptedSums(s);
    bool stop = true;
    gc.setRoundPointHookForTest([&](const Gc::RoundPointSiteForTest & site)
    {
        if (site.point == Gc::RoundPointForTest::AfterRequestsBeforeCommit && stop)
            throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped by the test");
    });
    s.drop("t2");
    s.publishSized(kNsB, "t9", {10, 11}, {"zz"});
    expectThrowsCodeWithMessage(DB::ErrorCodes::ABORTED, "stopped by the test", [&] { (void)runRegularRoundReclaiming(gc); });
    stop = false;
    EXPECT_FALSE(bytesAt(*s.backend, doomed_blob).has_value()) << "the failed round did not reach its deletes";

    ScopedLogCapture capture("CasGc", "warning");
    rebuildRound(gc);
    EXPECT_EQ(adoptedSums(s), folded);
    EXPECT_EQ(capture.count("CAS GC rebuild: `"), 0u) << capture.captured();
    foldRound(gc);
    EXPECT_EQ(adoptedSums(s), s.oracle());
    EXPECT_EQ(adoptedSums(s), s.modelOracle());
}

/// A round cut before any output, after its seal, or after its statistics object and deletes, before its `gc/state`
/// write; then a restart or a takeover, and the next fold. Every figure equals both independent counts.
TEST(CASGCRebuild, RestartOrTakeoverAfterEachOutputKeepsTheSumsExact)
{
    for (const auto point : {Gc::RoundPointForTest::AfterIntake, Gc::RoundPointForTest::AfterFoldSeal,
                             Gc::RoundPointForTest::AfterRequestsBeforeCommit})
    {
        for (const bool takeover : {false, true})
        {
            SCOPED_TRACE(fmt::format("point {}, {}", static_cast<int>(point), takeover ? "takeover" : "restart"));
            Churn h(4, 5);
            const String doomed = h.add(churnNamespace(0), {40}, {});
            const String t1 = h.add(churnNamespace(0), {1, 2, 4}, {"a"});
            h.add(churnNamespace(1), {2, 3}, {"bc", ""});
            h.fold();
            h.drop(doomed);
            h.fold();
            const String doomed_blob = h.s.layout().blobKey(blobOf(40));
            ASSERT_TRUE(bytesAt(*h.s.backend, doomed_blob).has_value());
            h.drop(t1);
            h.add(churnNamespace(1), {4, 10, 11}, {"zz"});
            h.gc->setRoundPointHookForTest([point](const Gc::RoundPointSiteForTest & site)
            {
                if (site.point == point)
                    throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped by the test");
            });
            expectThrowsCodeWithMessage(DB::ErrorCodes::ABORTED, "stopped by the test",
                [&] { (void)runRegularRoundReclaiming(*h.gc); });
            h.gc->setRoundPointHookForTest({});
            const bool deletes_ran = point == Gc::RoundPointForTest::AfterRequestsBeforeCommit;
            EXPECT_EQ(bytesAt(*h.s.backend, doomed_blob).has_value(), !deletes_ran)
                << "the cut round deletes the blob condemned before it only when it is cut after its deletes";
            if (takeover)
            {
                /// The takeover folds in the round that steals the lease.
                h.takeover();
                h.expectEqualsOracles("after the takeover");
            }
            else
                h.restart();
            h.fold();
            h.expectEqualsOracles("after the cut round");
        }
    }
}

/// Parts added and removed after the last fold, then a rebuild and more folds: the rebuild keeps the figures of the last
/// fold, and every fold after it equals both oracles.
TEST(CASGCRebuild, RebuildOverChangesSinceTheLastFoldThenFoldsEqualsTheOracle)
{
    Scenario s;
    Gc gc(s.store, kGc);
    churnOwners(s);
    foldRound(gc);
    const PoolPayloadSums folded = adoptedSums(s);
    s.drop("t1");
    s.publishSized(kNsB, "t9", {10, 11, 4}, {"zz"});
    rebuildRound(gc);
    EXPECT_EQ(adoptedSums(s), folded);
    for (int round = 0; round < 3; ++round)
    {
        foldRound(gc);
        s.store->renewWatermarkOnce();
        EXPECT_EQ(adoptedSums(s), s.oracle()) << "fold " << round;
        EXPECT_EQ(adoptedSums(s), s.modelOracle()) << "fold " << round;
    }
}

/// Changes since the last fold, then a `FORCE` rebuild. The rebuilt seal describes the owners at the adopted cursors:
/// its eight figures and every cursor equal the adopted seal's, so nothing is logged as drift. One fold later the
/// figures equal both oracles at the chain end.
TEST(CASGCRebuild, RebuildOverChangesSinceTheLastFoldEqualsTheAdoptedSeal)
{
    Scenario s;
    Gc gc(s.store, kGc);
    churnOwners(s);
    const ManifestRef promoted = s.addPrecommit(kNsA, "p1", {12, 13}, {"pp"});
    foldRound(gc);
    s.store->renewWatermarkOnce();
    const CasFoldSeal adopted = adoptedSeal(s);
    ASSERT_EQ(adopted.payload_sums, s.oracle());
    ASSERT_TRUE(isBlobSumsKnown(adopted.payload_sums));
    ASSERT_TRUE(isManifestSumsKnown(adopted.payload_sums));

    s.publishSized(kNsB, "t9", {10, 11, 4}, {"zz"});
    s.drop("t1");
    const ManifestRef removed_precommit = s.addPrecommit(kNsB, "p2", {14}, {"q"});
    s.promote(kNsA, "p1", promoted);
    s.removePrecommit(kNsB, "p2", removed_precommit);
    ASSERT_NE(s.oracle(), adopted.payload_sums) << "positive control: the changes move the figures";

    ScopedLogCapture capture("CasGc", "information");
    rebuildRound(gc);
    const CasFoldSeal rebuilt = adoptedSeal(s);
    EXPECT_EQ(rebuilt.payload_sums, adopted.payload_sums);
    ASSERT_EQ(rebuilt.ref_lives.size(), adopted.ref_lives.size());
    for (const auto & [life_id, row] : adopted.ref_lives)
        EXPECT_EQ(rebuilt.ref_lives.at(life_id), row) << "the rebuild changed the row of life " << u128ToHex(life_id);
    EXPECT_EQ(capture.count("CAS GC rebuild: `"), 0u) << capture.captured();
    EXPECT_EQ(capture.count("not compared"), 0u) << capture.captured();

    foldRound(gc);
    s.store->renewWatermarkOnce();
    EXPECT_EQ(adoptedSums(s), s.oracle());
    EXPECT_EQ(adoptedSums(s), s.modelOracle());
}

namespace
{

/// The keys listed under `prefix`.
std::set<String> keysUnder(Backend & backend, const String & prefix)
{
    std::set<String> keys;
    OperationForTest op(backend);
    (*op).forEachListedKey(prefix, [&](const ListedKey & k)
    {
        keys.insert(k.key);
        return true;
    }, Retry::standard());
    return keys;
}

/// The manifests the history owns and the blobs they name, by the test's own record.
std::pair<std::set<String>, std::set<String>> ownedKeys(const Scenario & s)
{
    std::set<String> manifests;
    std::set<String> blobs;
    for (const auto & [sequence, owner] : s.owned)
    {
        manifests.insert(s.layout().manifestKey(ManifestId{owner.first, owner.second}));
        for (const uint64_t blob : s.written.at(sequence).blobs)
            blobs.insert(s.layout().blobKey(blobOf(blob)));
    }
    return {std::move(manifests), std::move(blobs)};
}

}

namespace
{

/// Writes a snapshot of `ns` at the end of its chain, from the history's own record of its owners, and names it in
/// the checkpoint. False when the table has no checkpoint yet or one already names its last record.
bool snapshotTable(Churn & h, const RootNamespace & ns, const std::map<String, Churn::Precommit> & bodiless)
{
    OperationForTest op(*h.s.backend);
    const std::optional<NamespaceLifeId> life = CasRefCatalog::lifeIfCataloged(*op, h.s.layout(), ns);
    if (!life)
        return false;
    const std::optional<CkptSample> sample = readCkpt(*op, h.s.layout(), *life);
    if (!sample || !sample->ckpt.committed_through || sample->ckpt.checkpoint_snapshot_id == sample->ckpt.committed_through)
        return false;
    const RefTxnId through = *sample->ckpt.committed_through;
    RefTableSnapshot snapshot = minimalLiveSnapshot(ns.string(), through);
    for (const auto & [table, manifest] : h.s.live)
        if (manifest.ns == ns)
            snapshot.committed.push_back(committedRow(table, manifest.manifest_ref));
    std::map<String, ManifestRef> precommits;
    for (const std::map<String, Churn::Precommit> * owners : {&std::as_const(h.precommits), &bodiless})
        for (const auto & [table, precommit] : *owners)
            if (precommit.ns == ns)
                precommits.emplace(table, precommit.manifest_ref);
    for (const auto & [table, manifest_ref] : precommits)
        snapshot.precommits.push_back(RefOwnerBinding{RefOwnerKind::Precommit, table, manifest_ref});
    writeRefSnapshotRaw(*h.s.backend, h.s.layout(), snapshot);
    RefCkpt next = sample->ckpt;
    next.checkpoint_snapshot_id = through;
    replaceRecoverableCkptForRawFixture(*h.s.backend, h.s.layout(), ns, next);
    return true;
}

bool anyLifeHeld(Scenario & s)
{
    for (const auto & [life_id, row] : adoptedSeal(s).ref_lives)
        if (row.coverage.hold)
            return true;
    return false;
}

}

/// Seeded random histories with `FORCE` rebuilds at random points after the first fold. A precommit whose manifest
/// is absent holds its table, so a rebuild can count that table at the end of its chain and the others at their
/// cursors; a snapshot can lie above a table's cursor. Every fold with no table held equals both oracles. After
/// quiescence nothing owned is deleted, no garbage is left but the keys `may_stay` names, and a further rebuild
/// changes nothing.
/// `CAS_REBUILD_SEED` replays one history; `CAS_REBUILD_SEEDS` sets how many run.
TEST(CASGCRebuild, RandomHistoryWithRebuildsLeavesNoGarbage)
{
    uint64_t first_seed = 20261216;
    uint64_t seeds = 1000;
    if (const char * from_env = std::getenv("CAS_REBUILD_SEED"))
    {
        first_seed = std::strtoull(from_env, nullptr, 10);
        seeds = 1;
    }
    else if (const char * count = std::getenv("CAS_REBUILD_SEEDS"))
        seeds = std::strtoull(count, nullptr, 10);

    const String manifests_root = "p/cas/manifests/";
    std::map<String, size_t> kinds;
    for (uint64_t seed = first_seed; seed < first_seed + seeds; ++seed)
    {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937_64 rng(seed);
        const auto below = [&](uint64_t n) { return static_cast<uint64_t>(rng() % n); };
        std::vector<RootNamespace> tables_ns{churnNamespace(0), churnNamespace(1), churnNamespace(2)};
        uint64_t next_table_ns = tables_ns.size();
        const auto tableNamespace = [&] { return tables_ns[below(tables_ns.size())]; };
        Churn h(2, 3);
        uint64_t next_blob = 1;
        uint64_t next_shadow = 0;
        std::vector<RootNamespace> shadows;
        const auto freshBlobs = [&]
        {
            std::vector<uint64_t> out;
            const uint64_t count = 1 + below(3);
            for (uint64_t i = 0; i < count; ++i)
                out.push_back(next_blob++);
            return out;
        };
        const auto inlineFiles = [&] { return below(2) ? std::vector<String>{String(below(4), 'x')} : std::vector<String>{}; };
        const auto liveTables = [&]
        {
            std::vector<String> tables;
            for (const auto & [table, manifest] : h.s.live)
                if (std::find(shadows.begin(), shadows.end(), manifest.ns) == shadows.end())
                    tables.push_back(table);
            return tables;
        };
        /// Precommits whose manifest is absent, as if lost after it was written: the fold holds their table at the
        /// first of them until the manifest is back. Each is kept with the operation that added it.
        std::map<String, Churn::Precommit> bodiless;
        std::map<String, int> bodiless_since;
        /// The owners at the start of the operation, and those it landed.
        std::map<uint64_t, std::pair<RootNamespace, ManifestRef>> owned_before;
        const auto land = [&](String table)
        {
            const Churn::Precommit precommit = bodiless.at(table);
            h.s.writeSized(precommit.ns, precommit.blobs, inlineFiles(), precommit.manifest_ref);
            h.s.owned[precommit.manifest_ref.build_sequence] = {precommit.ns, precommit.manifest_ref};
            owned_before[precommit.manifest_ref.build_sequence] = {precommit.ns, precommit.manifest_ref};
            h.precommits[table] = precommit;
            bodiless.erase(table);
            bodiless_since.erase(table);
        };
        /// Keys a correct GC may leave, which this history does not reclaim with the orphan manifest sweep:
        /// - a fold with a held table deletes no manifest body, so the bodies whose removal it folds stay;
        /// - a rebuild counts a held table at the end of its chain, so the parts removed after its cursor stay with
        ///   their blobs.
        std::set<String> may_stay;
        /// The parts of each table removed after its fold cursor: build sequence to the operation that removed it.
        std::map<RootNamespace, std::map<uint64_t, int>> removed_after_cursor;
        /// The operation that wrote the record a held table's cursor stops before.
        std::map<RootNamespace, int> held_at;
        const auto fold = [&]
        {
            const bool suppressed = h.fold().deletion_suppressed;
            const CasFoldSeal seal = adoptedSeal(h.s);
            OperationForTest operation(*h.s.backend);
            std::map<RootNamespace, int> held_now;
            for (const auto & [table, since] : bodiless_since)
            {
                const RootNamespace & ns = bodiless.at(table).ns;
                const auto life = CasRefCatalog::lifeIfCataloged(*operation, h.s.layout(), ns);
                const auto row = life ? seal.ref_lives.find(life->incarnation) : seal.ref_lives.end();
                if (row != seal.ref_lives.end() && row->second.coverage.hold)
                    held_now[ns] = held_now.contains(ns) ? std::min(held_now[ns], since) : since;
            }
            held_at = held_now;
            for (auto & [ns, removed] : removed_after_cursor)
            {
                const int folded_before = held_at.contains(ns) ? held_at.at(ns) : std::numeric_limits<int>::max();
                std::erase_if(removed, [&](const auto & part)
                {
                    if (part.second >= folded_before)
                        return false;
                    if (suppressed)
                        may_stay.insert(h.s.layout().manifestKey(ManifestId{ns, ref(part.first, 1)}));
                    return true;
                });
            }
        };
        const auto quiesce = [&]
        {
            for (int round = 0; round < 6 || (round < 40 && anyLifeHeld(h.s)); ++round)
            {
                fold();
                h.s.store->renewWatermarkOnce();
            }
        };
        const auto expect_no_garbage = [&](const std::set<String> & owned, const String & prefix)
        {
            const std::set<String> present = keysUnder(*h.s.backend, prefix);
            std::set<String> unexpected;
            std::set_difference(present.begin(), present.end(), owned.begin(), owned.end(),
                                std::inserter(unexpected, unexpected.end()));
            std::erase_if(unexpected, [&](const String & key) { return may_stay.contains(key); });
            EXPECT_TRUE(unexpected.empty()) << "garbage under " << prefix << ": " << *unexpected.begin();
            EXPECT_TRUE(std::includes(present.begin(), present.end(), owned.begin(), owned.end()))
                << "a deleted owner under " << prefix;
        };

        constexpr int operations = 60;
        for (int op = 0; op < operations && !::testing::Test::HasFailure(); ++op)
        {
            owned_before = h.s.owned;
            const uint64_t kind = below(22);
            const std::vector<String> tables = liveTables();
            String executed = "none";
            if (kind < 5)
            {
                executed = "add";
                h.add(tableNamespace(), freshBlobs(), inlineFiles());
            }
            else if (kind < 8 && !tables.empty())
            {
                executed = "drop";
                h.drop(tables[below(tables.size())]);
            }
            else if (kind < 9 && tables.size() >= 2)
            {
                executed = "merge";
                const String first = tables[below(tables.size())];
                const String second = tables[below(tables.size())];
                std::vector<uint64_t> merged = h.s.live.at(first).blobs;
                const std::vector<uint64_t> more = h.s.live.at(second).blobs;
                merged.insert(merged.end(), more.begin(), more.end());
                h.add(h.s.live.at(first).ns, merged, inlineFiles());
                h.drop(first);
                if (second != first)
                    h.drop(second);
            }
            else if (kind < 11)
            {
                executed = "precommit";
                h.addPrecommit(tableNamespace(), freshBlobs(), inlineFiles());
            }
            else if (kind < 12 && !h.precommits.empty())
            {
                executed = "promote";
                h.promote(h.precommits.begin()->first);
            }
            else if (kind < 13 && !h.precommits.empty())
            {
                executed = "remove precommit";
                h.removePrecommit(std::prev(h.precommits.end())->first);
            }
            else if (kind < 14 && !tables.empty())
            {
                executed = "rename";
                h.rename(tables[below(tables.size())]);
            }
            else if (kind < 15 && !tables.empty())
            {
                executed = "freeze";
                const RootNamespace shadow{fmt::format("00/shadow/bk{}/{:02x}@cas@", next_shadow++, 0xa0)};
                shadows.push_back(shadow);
                h.add(shadow, h.s.live.at(tables[below(tables.size())]).blobs, {});
            }
            else if (kind < 16 && !shadows.empty())
            {
                executed = "unfreeze";
                const size_t at = below(shadows.size());
                h.removeNamespace(shadows[at]);
                shadows.erase(shadows.begin() + at);
            }
            else if (kind < 17)
            {
                executed = "drop table";
                const size_t at = below(tables_ns.size());
                /// The removal names every owner of the table, so its pending manifests land first.
                while (!bodiless.empty())
                    land(bodiless.begin()->first);
                h.removeNamespace(tables_ns[at]);
                tables_ns[at] = churnNamespace(next_table_ns++);
            }
            else if (kind < 18 && h.has_folded)
            {
                /// Before the first fold no seal is adopted, and the rebuild counts every table at the end of its chain.
                executed = "rebuild";
                const bool any_held = anyLifeHeld(h.s);
                const RebuildReport rep = h.gc->runRebuildRound(/*force*/ true, {}, nullptr, {});
                if (!rep.performed)
                {
                    /// A held table is counted at the end of its chain, which reads its precommit.
                    executed = "rebuild refused";
                    EXPECT_FALSE(bodiless.empty()) << rep.refusal;
                    EXPECT_NE(rep.refusal.find("live precommit"), String::npos) << rep.refusal;
                }
                else if (any_held)
                {
                    executed = "rebuild over a held table";
                    for (const auto & [ns, since] : held_at)
                        for (const auto & [sequence, removed_by] : removed_after_cursor[ns])
                        {
                            may_stay.insert(h.s.layout().manifestKey(ManifestId{ns, ref(sequence, 1)}));
                            for (const uint64_t blob : h.s.written.at(sequence).blobs)
                                may_stay.insert(h.s.layout().blobKey(blobOf(blob)));
                        }
                }
                if (rep.performed)
                {
                    for (const auto & [ns, since] : held_at)
                        removed_after_cursor.erase(ns);
                    held_at.clear();
                }
            }
            else if (kind < 19)
            {
                executed = "restart";
                h.restart();
            }
            else if (kind < 20)
            {
                executed = "bodiless precommit";
                const String table = "t" + std::to_string(h.next_table++);
                const RootNamespace ns = tableNamespace();
                const ManifestRef manifest_ref = ref(h.s.next_sequence++, 1);
                addPrecommitTransition(*h.s.backend, h.s.layout(), ns, UInt128(0), table, std::nullopt, manifest_ref);
                bodiless[table] = Churn::Precommit{ns, manifest_ref, freshBlobs()};
                bodiless_since[table] = op;
            }
            else if (kind < 21 && !bodiless.empty())
            {
                executed = "manifest restored";
                land(bodiless.begin()->first);
            }
            else if (kind < 22 && snapshotTable(h, tableNamespace(), bodiless))
                executed = "snapshot";
            ++kinds[executed];
            for (const auto & [sequence, owner] : owned_before)
                if (!h.s.owned.contains(sequence))
                    removed_after_cursor[owner.first].emplace(sequence, op);
            SCOPED_TRACE("operation " + std::to_string(op) + ", " + executed);
            if (!executed.starts_with("rebuild") && below(3) == 0)
            {
                ++kinds["fold"];
                fold();
                h.s.store->renewWatermarkOnce();
                if (!anyLifeHeld(h.s))
                    h.expectEqualsOracles("operation " + std::to_string(op));
            }
        }
        if (::testing::Test::HasFailure())
            break;

        while (!bodiless.empty())
            land(bodiless.begin()->first);
        quiesce();
        ASSERT_FALSE(anyLifeHeld(h.s)) << "a table is still held at quiescence";
        h.expectEqualsOracles("quiescence");
        const auto [manifests, blobs] = ownedKeys(h.s);
        expect_no_garbage(manifests, manifests_root);
        expect_no_garbage(blobs, h.s.layout().blobsPrefix());

        const CasFoldSeal before = adoptedSeal(h.s);
        rebuildRound(*h.gc);
        const CasFoldSeal after = adoptedSeal(h.s);
        EXPECT_EQ(after.payload_sums, before.payload_sums) << "a rebuild at quiescence changed the figures";
        EXPECT_EQ(after.ref_lives, before.ref_lives) << "a rebuild at quiescence changed a row";
        quiesce();
        h.expectEqualsOracles("quiescence after the last rebuild");
        expect_no_garbage(manifests, manifests_root);
        expect_no_garbage(blobs, h.s.layout().blobsPrefix());
        if (::testing::Test::HasFailure())
            break;
    }
    std::cout << "[random rebuild histories] seeds=" << seeds;
    for (const auto & [name, count] : kinds)
        std::cout << " " << name << "=" << count;
    std::cout << std::endl;
    for (const char * name : {"add", "drop", "merge", "precommit", "promote", "remove precommit", "rename", "freeze", "unfreeze",
                              "drop table", "rebuild", "restart", "fold", "bodiless precommit", "manifest restored", "snapshot",
                              "rebuild over a held table"})
        EXPECT_GT(kinds[name], 0u) << name << " never happened";
}

namespace
{

RefTxnId adoptedCursorOf(Scenario & s, const RootNamespace & ns)
{
    return adoptedSeal(s).ref_lives.at(catalogLifeIdForTest(*s.backend, s.layout(), ns)).coverage.last_folded_ref_id;
}

/// A forced rebuild's report, or a test failure naming what it threw.
std::optional<RebuildReport> rebuildReport(Gc & gc)
{
    try
    {
        return gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    }
    catch (const DB::Exception & e)
    {
        ADD_FAILURE() << "the rebuild threw: " << e.message();
        return std::nullopt;
    }
}

}

/// A committed part added after the last fold whose manifest is lost: the rebuild refuses and names the part, as it does
/// for any committed part whose manifest it cannot read, and adopts nothing. With the manifest in place it succeeds.
TEST(CASGCRebuild, CommittedPartAddedAfterTheLastFoldWithoutItsManifestRefuses)
{
    for (const bool lose_manifest : {true, false})
    {
        SCOPED_TRACE(lose_manifest ? "manifest lost" : "manifest present");
        Scenario s;
        Gc gc(s.store, kGc);
        s.publishSized(kNsA, "a", {1, 2}, {});
        foldRound(gc);
        s.store->renewWatermarkOnce();
        const ManifestRef added = s.addPrecommit(kNsA, "b", {2}, {});
        s.promote(kNsA, "b", added);
        s.drop("a");
        if (lose_manifest)
            deleteManifestBody(*s.backend, s.layout(), ManifestId{kNsA, added});
        const AdoptedFold before = adoptedOf(*s.backend, s.layout());

        const std::optional<RebuildReport> rep = rebuildReport(gc);
        ASSERT_TRUE(rep.has_value());
        if (lose_manifest)
        {
            EXPECT_FALSE(rep->performed);
            EXPECT_NE(rep->refusal.find("committed ref '00/aa@cas@/b' names a missing or invalid part manifest"), String::npos)
                << rep->refusal;
            EXPECT_EQ(adoptedOf(*s.backend, s.layout()), before) << "a refused rebuild adopted a baseline";
            continue;
        }
        ASSERT_TRUE(rep->performed) << rep->refusal;
        foldRound(gc);
        EXPECT_EQ(adoptedSums(s), s.oracle());
        EXPECT_EQ(adoptedSums(s), s.modelOracle());
    }
}

/// A part removed after the last fold whose manifest can no longer be used: absent, or bytes that do not decode. The
/// fold after a rebuild at the adopted cursor would read that body for the removal and hold or throw, so the rebuild
/// counts that table at the end of its chain and warns; another table keeps its cursor. The part was either folded
/// before its removal, or added and removed after the last fold. Every fold after the rebuild completes without a
/// hold and equals both oracles.
TEST(CASGCRebuild, RemovedPartWithAnUnusableManifestRebuildsItsTableAtTheChainEnd)
{
    for (const bool absent : {true, false})
        for (const bool folded_before_removal : {true, false})
        {
            SCOPED_TRACE(fmt::format("{} manifest, part {}", absent ? "absent" : "undecodable",
                                     folded_before_removal ? "folded before its removal" : "added and removed after the fold"));
            Scenario s;
            Gc gc(s.store, kGc);
            s.publishSized(kNsA, "kept", {1, 2}, {"k"});
            s.addPrecommit(kNsA, "unfinished", {6}, {});
            s.publishSized(kNsB, "b_kept", {2}, {});
            s.publishSized(kNsB, "b_removed", {3}, {"r"});
            if (folded_before_removal)
                s.publishSized(kNsA, "spoiled", {2, 4}, {"s"});
            foldRound(gc);
            s.store->renewWatermarkOnce();
            const RefTxnId a_cursor = adoptedCursorOf(s, kNsA);
            const RefTxnId b_cursor = adoptedCursorOf(s, kNsB);

            if (!folded_before_removal)
                s.publishSized(kNsA, "spoiled", {2, 4}, {"s"});
            const ManifestId spoiled{kNsA, s.live.at("spoiled").manifest_ref};
            s.drop("spoiled");
            s.publishSized(kNsA, "added", {5}, {});
            s.drop("b_removed");
            if (absent)
                deleteManifestBody(*s.backend, s.layout(), spoiled);
            else
                putRaw(*s.backend, s.layout().manifestKey(spoiled), "not a manifest");

            ScopedLogCapture capture("CasGc", "information");
            const std::optional<RebuildReport> rep = rebuildReport(gc);
            if (!rep)
                continue;
            ASSERT_TRUE(rep->performed) << rep->refusal;
            EXPECT_EQ(capture.count("namespace '00/aa@cas@' is rebuilt at the end of its ref chain"), 1u) << capture.captured();
            EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 1u) << capture.captured();
            /// `kept` and `added` at the chain end of the first table, `b_kept` and `b_removed` at the cursor of the other.
            /// `unfinished` is counted once although the first table is read twice.
            EXPECT_EQ(rep->committed_refs, 4u);
            EXPECT_EQ(rep->live_precommits, 1u);
            EXPECT_LT(a_cursor, adoptedCursorOf(s, kNsA)) << "the table with the unusable manifest kept its cursor";
            EXPECT_EQ(adoptedCursorOf(s, kNsB), b_cursor) << "the other table left its cursor";

            for (int round = 0; round < 3; ++round)
            {
                SCOPED_TRACE("fold " + std::to_string(round));
                try
                {
                    const RoundReport report = foldRound(gc);
                    s.store->renewWatermarkOnce();
                    EXPECT_EQ(report.namespaces_held, 0u);
                }
                catch (const DB::Exception & e)
                {
                    ADD_FAILURE() << "the fold threw: " << e.message();
                    break;
                }
                EXPECT_EQ(adoptedSums(s), s.oracle());
                EXPECT_EQ(adoptedSums(s), s.modelOracle());
            }
        }
}

namespace
{

/// `text`, a decoded object, with the compatibility version of its header line set to `version`.
String withHeaderVersion(String text, uint32_t version)
{
    const size_t line_end = text.find('\n');
    const size_t at = text.rfind("\"v\":", line_end);
    if (line_end == String::npos || at == String::npos)
        throw std::runtime_error("the object has no header version");
    const size_t digits = at + 4;
    text.replace(digits, text.find('}', digits) - digits, std::to_string(version));
    return text;
}

}

/// A part removed after the last fold whose manifest is not damaged but cannot be read now: a body in a newer format,
/// which this server reads after its upgrade, or a store answer the request layer rejects. The rebuild throws and adopts
/// nothing, so a rerun can succeed, instead of rebuilding the table at the end of its chain.
TEST(CASGCRebuild, RemovedPartWhoseManifestCannotBeReadNowFailsTheRebuild)
{
    for (const bool newer_format : {true, false})
    {
        SCOPED_TRACE(newer_format ? "manifest in a newer format" : "store error on the manifest read");
        const auto backend = std::make_shared<SweepReadHookBackend>();
        Scenario s(/*max_defer_rounds*/ 0, /*intent_create_budget*/ 0, backend);
        Gc gc(s.store, kGc);
        s.publishSized(kNsA, "kept", {1, 2}, {"k"});
        s.publishSized(kNsA, "spoiled", {2, 4}, {"s"});
        foldRound(gc);
        s.store->renewWatermarkOnce();
        const String key = s.layout().manifestKey(ManifestId{kNsA, s.live.at("spoiled").manifest_ref});
        s.drop("spoiled");
        if (newer_format)
            putRaw(*s.backend, key, withHeaderVersion(openObject(FormatId::PartManifest, *bytesAt(*s.backend, key)), G_BUILD + 1));
        else
            backend->arm(key, 1, []
            {
                throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "injected invalid answer to the manifest read");
            });
        const AdoptedFold before = adoptedOf(*s.backend, s.layout());

        ScopedLogCapture capture("CasGc", "information");
        try
        {
            gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
            ADD_FAILURE() << "the rebuild did not throw";
        }
        catch (const DB::Exception & e)
        {
            EXPECT_EQ(e.code(), newer_format ? DB::ErrorCodes::UNKNOWN_FORMAT_VERSION : DB::ErrorCodes::CORRUPTED_DATA)
                << e.message();
        }
        if (!newer_format)
            EXPECT_TRUE(backend->didFire());
        EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 0u) << capture.captured();
        EXPECT_EQ(adoptedOf(*s.backend, s.layout()), before) << "a failed rebuild adopted a baseline";
    }
}

/// A part removed after the last fold names a blob of an algorithm another server admitted after this one read the pool
/// meta. Reading its manifest makes this server read the pool meta again, and the store fails that read: the rebuild
/// throws and adopts nothing, instead of rebuilding the table at the end of its chain.
TEST(CASGCRebuild, PoolMetaReadFailingForARemovedPartFailsTheRebuild)
{
    const auto backend = std::make_shared<SweepReadHookBackend>();
    Scenario s(/*max_defer_rounds*/ 0, /*intent_create_budget*/ 0, backend);
    Gc gc(s.store, kGc);
    s.publishSized(kNsA, "kept", {1, 2}, {"k"});
    foldRound(gc);
    s.store->renewWatermarkOnce();
    const PoolPtr admitting = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "other", .blob_hash_algo = BlobHashAlgo::Sha256,
                   .blob_hash_allow_new = true});
    ASSERT_FALSE(s.store->isAlgoAdmitted(BlobHashAlgo::Sha256)) << "positive control: the cache of this server misses";

    ManifestEntry entry;
    entry.path = "data.bin";
    entry.placement = EntryPlacement::Blob;
    entry.ref = BlobRef{BlobHashAlgo::Sha256, codecFor(BlobHashAlgo::Sha256).fromHex(String(64, 'a'))};
    entry.blob_size = 1;
    const ManifestRef removed = ref(s.next_sequence++, 1);
    writeManifestRaw(*backend, s.layout(), kNsA, removed, {entry});
    publishCommittedTransition(*backend, s.layout(), kNsA, "removed", std::nullopt, removed);
    dropRefTransition(*backend, s.layout(), kNsA, "removed", removed);
    const AdoptedFold before = adoptedOf(*s.backend, s.layout());

    backend->arm(s.layout().poolMetaKey(), 1, []
    {
        throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "injected invalid answer to the pool meta read");
    });
    ScopedLogCapture capture("CasGc", "information");
    try
    {
        gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
        ADD_FAILURE() << "the rebuild did not throw";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::CORRUPTED_DATA) << e.message();
        EXPECT_NE(e.message().find("injected invalid answer to the pool meta read"), String::npos) << e.message();
    }
    EXPECT_TRUE(backend->didFire());
    EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 0u) << capture.captured();
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()), before) << "a failed rebuild adopted a baseline";
}

/// The first record after the adopted cursor is in a newer format when the rebuild walks the records after that cursor,
/// after its replay read the record in the current one. This server reads it after its upgrade, so the rebuild throws
/// and adopts nothing, instead of rebuilding the table at the end of its chain.
TEST(CASGCRebuild, RecordAfterTheCursorInANewerFormatFailsTheRebuild)
{
    struct Seeded
    {
        std::shared_ptr<SweepReadHookBackend> backend = std::make_shared<SweepReadHookBackend>();
        std::unique_ptr<Scenario> s;
        std::unique_ptr<Gc> gc;
        String key;
    };
    const auto seed = []
    {
        Seeded seeded;
        seeded.s = std::make_unique<Scenario>(/*max_defer_rounds*/ 0, /*intent_create_budget*/ 0, seeded.backend);
        Scenario & s = *seeded.s;
        seeded.gc = std::make_unique<Gc>(s.store, kGc);
        s.publishSized(kNsA, "kept", {1, 2}, {"k"});
        s.publishSized(kNsA, "removed", {2, 4}, {"r"});
        foldRound(*seeded.gc);
        s.store->renewWatermarkOnce();
        const RefTxnId cursor = adoptedCursorOf(s, kNsA);
        s.drop("removed");
        const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(kNsA, catalogLifeIdForTest(*s.backend, s.layout(), kNsA));
        seeded.key = s.layout().refLogKey(life, RefTxnId{cursor.writer_epoch, cursor.ref_sequence + 1});
        return seeded;
    };
    /// The walk after the cursor reads that record last: count the reads on a twin pool.
    uint64_t reads = 0;
    {
        Seeded twin = seed();
        const uint64_t before = twin.backend->getCount(twin.key);
        ASSERT_TRUE(twin.gc->runRebuildRound(/*force*/ true, {}, nullptr, {}).performed);
        reads = twin.backend->getCount(twin.key) - before;
    }
    ASSERT_GT(reads, 1u) << "positive control: the replay and the walk both read the record";

    Seeded seeded = seed();
    Scenario & s = *seeded.s;
    seeded.backend->arm(seeded.key, reads, [&]
    {
        putRaw(*s.backend, seeded.key,
               withHeaderVersion(openObject(FormatId::RefLog, *bytesAt(*s.backend, seeded.key)), G_BUILD + 1));
    });
    const AdoptedFold before = adoptedOf(*s.backend, s.layout());
    ScopedLogCapture capture("CasGc", "information");
    try
    {
        seeded.gc->runRebuildRound(/*force*/ true, {}, nullptr, {});
        ADD_FAILURE() << "the rebuild did not throw";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::UNKNOWN_FORMAT_VERSION) << e.message();
    }
    EXPECT_TRUE(seeded.backend->didFire());
    EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 0u) << capture.captured();
    EXPECT_EQ(adoptedOf(*s.backend, s.layout()), before) << "a failed rebuild adopted a baseline";
}

/// The fold seal the rebuild carries holds from cannot be read now: the store fails its read, or it is in a newer format.
/// The rebuild throws that error unchanged, not one that calls the seal undecodable and the pool lost, both for the seal
/// `gc/state` adopted and for the newest one found when `gc/state` is lost.
TEST(CASGCRebuild, FoldSealThatCannotBeReadNowIsNotCalledUndecodable)
{
    for (const bool state_lost : {false, true})
        for (const bool newer_format : {true, false})
        {
            SCOPED_TRACE(fmt::format("{} seal, {}", state_lost ? "enumerated" : "adopted",
                                     newer_format ? "newer format" : "store error on its read"));
            const auto backend = std::make_shared<SweepReadHookBackend>();
            Scenario s(/*max_defer_rounds*/ 0, /*intent_create_budget*/ 0, backend);
            Gc gc(s.store, kGc);
            churnOwners(s);
            foldRound(gc);
            const AdoptedFold adopted = adoptedOf(*s.backend, s.layout());
            const String key = s.layout().foldSealKey(adopted.generation, adopted.attempt);
            if (newer_format)
                putRaw(*s.backend, key, withHeaderVersion(*bytesAt(*s.backend, key), G_BUILD + 1));
            else
                backend->arm(key, 1, []
                {
                    throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "injected invalid answer to the seal read");
                });
            if (state_lost)
            {
                OperationForTest op(*s.backend);
                const auto state = (*op).read(s.layout().gcStateKey(), Retry::standard());
                ASSERT_TRUE(state.has_value());
                ASSERT_EQ((*op).remove(s.layout().gcStateKey(), state->etag, Retry::once()), Removal::Removed);
            }

            Gc rebuilder(s.store, state_lost ? hexToU128("00000000000000000000000000000003") : kGc);
            try
            {
                rebuilder.runRebuildRound(/*force*/ true, {}, nullptr, {});
                ADD_FAILURE() << "the rebuild did not throw";
            }
            catch (const DB::Exception & e)
            {
                EXPECT_EQ(e.code(), newer_format ? DB::ErrorCodes::UNKNOWN_FORMAT_VERSION : DB::ErrorCodes::CORRUPTED_DATA)
                    << e.message();
                EXPECT_EQ(e.message().find("must be recreated"), String::npos) << e.message();
                if (!newer_format)
                    EXPECT_NE(e.message().find("injected invalid answer to the seal read"), String::npos) << e.message();
            }
            if (!newer_format)
                EXPECT_TRUE(backend->didFire());
        }
}

/// A table the last fold held, and a table of a fold seal found by enumeration after `gc/state` was lost, are rebuilt at
/// the end of their chains: the parts removed after their cursors are not reclaimed, so the rebuild warns for each such
/// table with records after its cursor, and not for a table without them.
TEST(CASGCRebuild, TableRebuiltAtTheChainEndWithoutAWindowWarns)
{
    for (const bool held : {true, false})
    {
        SCOPED_TRACE(held ? "held table" : "seal found by enumeration");
        Scenario s;
        Gc gc(s.store, kGc);
        s.publishSized(kNsA, "kept", {1, 2}, {"k"});
        s.publishSized(kNsA, "removed", {2, 4}, {"r"});
        s.publishSized(kNsB, "b_kept", {5}, {});
        foldRound(gc);
        s.store->renewWatermarkOnce();
        std::optional<ManifestRef> late_body;
        if (held)
        {
            late_body = ref(s.next_sequence++, 1);
            const uint64_t sequence = appendRefLogSeed(*s.backend, s.layout(), kNsA, publishCommittedOps("late", *late_body));
            publishRecoverableCkptForSemanticWrapper(*s.backend, s.layout(), kNsA, RefTxnId{1, sequence});
            s.owned[late_body->build_sequence] = {kNsA, *late_body};
            const RoundReport report = foldRound(gc);
            ASSERT_EQ(report.namespaces_held, 1u) << "positive control: the table is held";
        }
        s.drop("removed");
        if (held)
            s.writeSized(kNsA, {6}, {}, *late_body);
        else
        {
            OperationForTest op(*s.backend);
            const auto state = (*op).read(s.layout().gcStateKey(), Retry::standard());
            ASSERT_TRUE(state.has_value());
            ASSERT_EQ((*op).remove(s.layout().gcStateKey(), state->etag, Retry::once()), Removal::Removed);
        }

        Gc rebuilder(s.store, held ? kGc : hexToU128("00000000000000000000000000000003"));
        ScopedLogCapture capture("CasGc", "information");
        const std::optional<RebuildReport> rep = rebuildReport(rebuilder);
        ASSERT_TRUE(rep.has_value());
        ASSERT_TRUE(rep->performed) << rep->refusal;
        EXPECT_EQ(capture.count("namespace '00/aa@cas@' is rebuilt at the end of its ref chain"), 1u) << capture.captured();
        EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 1u) << capture.captured();
    }
}

/// A precommit whose manifest is absent (lost after it was written), removed after the last fold: the fold skipped the
/// precommit, and the fold after the rebuild skips its removal too. The rebuild keeps the table at its cursor without
/// a warning, and reclaims a committed part removed in the same window.
TEST(CASGCRebuild, RemovedPrecommitThatNeverActivatedKeepsItsTableAtTheCursor)
{
    Scenario s;
    raiseFloorOfSrv(s);
    Gc gc(s.store, kGc);
    s.publishSized(kDeadNs, "kept", {1}, {"xy"});
    s.publishSized(kDeadNs, "gone", {2}, {});
    const ManifestRef never_written = ref(s.next_sequence++, 1);
    addPrecommitTransition(*s.backend, s.layout(), kDeadNs, UInt128(0), "t1", std::nullopt, never_written);
    foldRound(gc);
    s.store->renewWatermarkOnce();
    const RefTxnId cursor = adoptedCursorOf(s, kDeadNs);
    s.removePrecommit(kDeadNs, "t1", never_written);
    s.drop("gone");

    ScopedLogCapture capture("CasGc", "information");
    const std::optional<RebuildReport> rep = rebuildReport(gc);
    ASSERT_TRUE(rep.has_value());
    ASSERT_TRUE(rep->performed) << rep->refusal;
    EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 0u) << capture.captured();
    EXPECT_EQ(adoptedCursorOf(s, kDeadNs), cursor);
    const RoundReport report = foldRound(gc);
    EXPECT_EQ(report.namespaces_held, 0u);
    EXPECT_EQ(adoptedSums(s), s.oracle());
    EXPECT_EQ(adoptedSums(s), s.modelOracle());
}

/// A precommit folded before the last fold and promoted after it is an unfinished part at the adopted cursor, so the
/// rebuild reports it among the live precommits, whether the promoted part survives or is removed after the promote.
TEST(CASGCRebuild, PartPromotedAfterTheLastFoldIsReportedAsUnfinished)
{
    for (const bool removed : {false, true})
    {
        SCOPED_TRACE(removed ? "removed after the promote" : "kept");
        Scenario s;
        Gc gc(s.store, kGc);
        s.publishSized(kNsA, "kept", {1}, {});
        const ManifestRef promoted = s.addPrecommit(kNsA, "p", {2}, {});
        foldRound(gc);
        s.store->renewWatermarkOnce();
        s.promote(kNsA, "p", promoted);
        if (removed)
        {
            dropRefTransition(*s.backend, s.layout(), kNsA, "p", promoted);
            s.owned.erase(promoted.build_sequence);
        }

        const std::optional<RebuildReport> rep = rebuildReport(gc);
        ASSERT_TRUE(rep.has_value());
        ASSERT_TRUE(rep->performed) << rep->refusal;
        EXPECT_EQ(rep->committed_refs, 1u);
        EXPECT_EQ(rep->live_precommits, 1u);
        foldRound(gc);
        EXPECT_EQ(adoptedSums(s), s.oracle());
    }
}
