#include <gtest/gtest.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCatalogFormat.h>
#include <Common/ErrorCodes.h>
#include <Disks/tests/cas_format_test_battery.h>
#include <Disks/tests/cas_test_helpers.h>
#include <fmt/format.h>
#include <limits>

using namespace DB::Cas;

/// The GC-reclaim tests that used to live here (`AbandonedPrecommitOrphansManifestUntilFix`,
/// `ReclaimIsIdempotentAndSelfTerminating`, `SkipPreservedForLivePrecommitAndForNoPrecommit`,
/// `DoubleRemovalOfReclaimedPrecommitIsIdempotent`) were removed with the snapshot+log ref model.
/// They asserted that GC reclaims an abandoned precommit once the mount watermark proves it dead, and
/// that the token-diff Skip optimization self-terminates. Per spec §Responsibility Boundary, reclaiming
/// an abandoned precommit is now the WRITER's job (it appends the exact `owner_transition` removal), and
/// the token-diff Skip machinery (`computeDiscoverDecisions`/`discoverDecisionsForTest`) no longer exists
/// -- the "did it change" signal is simply logs above the durable cursor. There is no GC-side reclaim to
/// assert, so these tests are obsolete rather than adaptable.
///
/// The live-precommit watermark fields (`has_live_precommit`/`min_live_precommit_*`) that fed that
/// removed reclaim were deleted from `RefCoverage` with it (T13). The still-meaningful fold-seal
/// assertion is the round-trip of `last_folded_ref_id` -- the per-table durable ref cursor that replaced
/// them in the same struct under the snapshot+log ref model.
TEST(CASFoldSealCodec, RefLifeCoverageRoundTripsLastFoldedRefId)
{
    CasFoldSeal seal;
    seal.generation = 3;
    seal.parent_generation = 2;
    RefCoverage cov;
    cov.classification = CoverageClass::Unchanged;
    cov.last_folded_ref_id = RefTxnId{4, 11};
    constexpr UInt128 life_id{1};
    seal.ref_lives[life_id].coverage = cov;

    const CasFoldSeal back = decodeFoldSeal(encodeFoldSeal(seal));
    const RefCoverage & r = back.ref_lives.at(life_id).coverage;
    EXPECT_EQ(r.last_folded_ref_id, (RefTxnId{4, 11}));

    /// Default (nothing folded) round-trips as {0,0}.
    CasFoldSeal empty_seal;
    constexpr UInt128 empty_life_id{2};
    empty_seal.ref_lives[empty_life_id].coverage = RefCoverage{};
    const CasFoldSeal e_back = decodeFoldSeal(encodeFoldSeal(empty_seal));
    EXPECT_EQ(e_back.ref_lives.at(empty_life_id).coverage.last_folded_ref_id, (RefTxnId{}));
}

namespace DB::ErrorCodes
{
    extern const int CORRUPTED_DATA;
    extern const int LIMIT_EXCEEDED;
}

namespace
{

CasFoldSeal sealWithAllSums()
{
    CasFoldSeal seal;
    seal.generation = 5;
    seal.parent_generation = 4;
    seal.payload_sums = PoolPayloadSums{
        .blobs_referenced = 0,
        .blob_references = 1,
        .blobs_referenced_payload_bytes = 22,
        .blob_references_payload_bytes = std::numeric_limits<uint64_t>::max(),
        .manifests_owned = 5,
        .manifests_owned_stored_bytes = 66,
        .inline_files = 7,
        .inline_payload_bytes = 888};
    return seal;
}

std::string sealWithMeta(const std::string & meta_line)
{
    return currentFormatHeader("cas_fold_seal") + meta_line + "\n{\"n\":0}\n";
}

}

TEST(CASFoldSealCodec, PayloadSumsRoundTrip)
{
    const CasFoldSeal seal = sealWithAllSums();
    EXPECT_EQ(decodeFoldSeal(encodeFoldSeal(seal)).payload_sums, seal.payload_sums);

    CasFoldSeal one;
    one.generation = 5;
    one.parent_generation = 4;
    one.payload_sums.blob_references = 9;
    const PoolPayloadSums back = decodeFoldSeal(encodeFoldSeal(one)).payload_sums;
    EXPECT_EQ(back.blob_references, std::optional<uint64_t>(9));
    PoolPayloadSums expected;
    expected.blob_references = 9;
    EXPECT_EQ(back, expected);
}

TEST(CASFoldSealCodec, SealWithoutSumsDecodesUnknown)
{
    const CasFoldSeal decoded = decodeFoldSeal(sealWithMeta("{\"generation\":\"5\",\"parent_generation\":\"4\"}"));
    EXPECT_EQ(decoded.payload_sums, PoolPayloadSums{});
}

TEST(CASFoldSealCodec, MalformedSumValueIsUnknown)
{
    const CasFoldSeal decoded = decodeFoldSeal(sealWithMeta(
        "{\"generation\":\"5\",\"parent_generation\":\"4\",\"inline_files\":\"12x\","
        "\"manifests_owned\":\"+3\",\"blob_references\":\"\",\"blobs_referenced\":\"7\"}"));
    EXPECT_FALSE(decoded.payload_sums.inline_files);
    EXPECT_FALSE(decoded.payload_sums.manifests_owned);
    EXPECT_FALSE(decoded.payload_sums.blob_references);
    EXPECT_EQ(decoded.payload_sums.blobs_referenced, std::optional<uint64_t>(7));
}

TEST(CASFoldSealCodec, OutOfRangeSumValueIsUnknown)
{
    for (const char * value : {"18446744073709551616", "123456789012345678901", "-1"})
    {
        const CasFoldSeal decoded = decodeFoldSeal(sealWithMeta(
            fmt::format("{{\"generation\":\"5\",\"parent_generation\":\"4\",\"inline_files\":\"{}\","
                        "\"blobs_referenced\":\"7\"}}", value)));
        EXPECT_FALSE(decoded.payload_sums.inline_files) << value;
        EXPECT_EQ(decoded.payload_sums.blobs_referenced, std::optional<uint64_t>(7)) << value;
    }
}

TEST(CASFoldSealCodec, DuplicateSumKeyIsCorrupted)
{
    tests::expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        decodeFoldSeal(sealWithMeta(
            "{\"generation\":\"5\",\"parent_generation\":\"4\",\"inline_files\":\"1\",\"inline_files\":\"2\"}"));
    });
}

TEST(CASFoldSealCodec, NonStringSumValueIsUnknown)
{
    const CasFoldSeal decoded = decodeFoldSeal(sealWithMeta(
        "{\"generation\":\"5\",\"parent_generation\":\"4\",\"inline_files\":null,\"manifests_owned\":7,"
        "\"blob_references\":{\"a\":1},\"blobs_referenced\":[\"1\"],\"inline_payload_bytes\":\"3\"}"));
    EXPECT_EQ(decoded.payload_sums.inline_payload_bytes, std::optional<uint64_t>(3));
    PoolPayloadSums expected;
    expected.inline_payload_bytes = 3;
    EXPECT_EQ(decoded.payload_sums, expected);
}

TEST(CASFoldSealCodec, BrokenJsonInSumIsCorrupted)
{
    tests::expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        decodeFoldSeal(sealWithMeta("{\"generation\":\"5\",\"parent_generation\":\"4\",\"inline_files\":\"12"));
    });
}

TEST(CASFoldSealCodec, FixedReservationCoversSums)
{
    CasFoldSeal seal;
    seal.generation = std::numeric_limits<uint64_t>::max();
    seal.parent_generation = std::numeric_limits<uint64_t>::max();
    constexpr uint64_t max = std::numeric_limits<uint64_t>::max();
    seal.payload_sums = PoolPayloadSums{max, max, max, max, max, max, max, max};
    EXPECT_LE(encodeFoldSeal(seal).size() + std::numeric_limits<uint64_t>::digits10, foldSealFixedBytes());
}

TEST(CASFoldSealCodec, SealOverCapWithSumsIsEncodedWithout)
{
    const CasFoldSeal original = sealWithAllSums();
    CasFoldSeal bare = original;
    bare.payload_sums = {};
    const uint64_t without = encodeFoldSeal(bare).size();
    const uint64_t with = encodeFoldSeal(original).size();
    ASSERT_GT(with, without);

    CasFoldSeal seal = original;
    const EncodedFoldSeal dropped = encodeFoldSealFittingSums(seal, with - 1);
    EXPECT_TRUE(dropped.is_sums_dropped);
    EXPECT_EQ(dropped.bytes.size(), without);
    EXPECT_EQ(seal.payload_sums, PoolPayloadSums{});

    CasFoldSeal fits = original;
    const EncodedFoldSeal kept = encodeFoldSealFittingSums(fits, with);
    EXPECT_FALSE(kept.is_sums_dropped);
    EXPECT_EQ(kept.bytes, encodeFoldSeal(original));
    EXPECT_EQ(fits.payload_sums, original.payload_sums);

    CasFoldSeal too_small = original;
    tests::expectThrowsCode(DB::ErrorCodes::LIMIT_EXCEEDED, [&] { encodeFoldSealFittingSums(too_small, without - 1); });
}
