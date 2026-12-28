#include "cas_format_test_battery.h"
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldStatsFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <Common/Exception.h>

#include <algorithm>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace DB::Cas;

namespace DB::ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int CORRUPTED_DATA;
    extern const int LIMIT_EXCEEDED;
    extern const int UNKNOWN_FORMAT_VERSION;
}

namespace
{
constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();

FoldStatsHead fullHead()
{
    FoldStatsHead head;
    head.generation = 7;
    head.attempt = 3;
    head.seal_checksum = UInt128{0xABCDEF};
    head.round = 12;
    head.written_at_ms = 1'700'000'000'000;
    head.gc_id = UInt128{0x11};
    head.server_root_id = "srv1";
    head.namespaces_live = 5;
    head.namespaces_creating = 1;
    head.namespaces_removing = 2;
    head.namespaces_stuck_removing = 0;
    head.oldest_removing_round = 9;
    head.namespaces_held = 1;
    head.server_roots_live = 3;
    head.server_roots_fenced = 1;
    head.ref_log_objects = 40;
    head.blobs_condemned = 9;
    head.blobs_condemned_stored_bytes = 123456;
    head.oldest_candidate_condemn_round = 8;
    head.blobs_referenced = 100;
    head.blob_references = 250;
    head.blobs_referenced_payload_bytes = 4096;
    head.blob_references_payload_bytes = 9000;
    head.manifests_owned = 11;
    head.manifests_owned_stored_bytes = 2200;
    head.inline_files = 0;
    head.inline_payload_bytes = 0;
    return head;
}

FoldStats fullStats()
{
    FoldStats stats;
    stats.head = fullHead();
    stats.shards = {{0, 60, 150}, {1, 40, 100}};
    stats.is_complete = true;
    return stats;
}

constexpr std::string_view kGoldenBody =
    "{\"generation\":\"7\",\"attempt\":\"3\",\"seal_checksum\":\"00000000000000000000000000abcdef\","
    "\"round\":\"12\",\"written_at_ms\":\"1700000000000\",\"gc_id\":\"00000000000000000000000000000011\","
    "\"server_root_id\":\"srv1\",\"namespaces_live\":\"5\",\"namespaces_creating\":\"1\","
    "\"namespaces_removing\":\"2\",\"namespaces_stuck_removing\":\"0\",\"oldest_removing_round\":\"9\",\"namespaces_held\":\"1\","
    "\"server_roots_live\":\"3\",\"server_roots_fenced\":\"1\",\"ref_log_objects\":\"40\","
    "\"blobs_condemned\":\"9\",\"blobs_condemned_stored_bytes\":\"123456\",\"oldest_candidate_condemn_round\":\"8\","
    "\"blobs_referenced\":\"100\",\"blob_references\":\"250\","
    "\"blobs_referenced_payload_bytes\":\"4096\",\"blob_references_payload_bytes\":\"9000\","
    "\"manifests_owned\":\"11\",\"manifests_owned_stored_bytes\":\"2200\","
    "\"inline_files\":\"0\",\"inline_payload_bytes\":\"0\"}\n"
    "{\"shard\":\"0\",\"blobs_referenced\":\"60\",\"blob_references\":\"150\"}\n"
    "{\"shard\":\"1\",\"blobs_referenced\":\"40\",\"blob_references\":\"100\"}\n"
    "{\"head_end\":2}\n"
    "{\"n\":0}\n";

String goldenText()
{
    return currentFormatHeader("cas_fold_stats") + String(kGoldenBody);
}

template <typename F>
void expectCode(int code, F && f)
{
    try
    {
        f();
        FAIL() << "expected exception code " << code;
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), code) << e.message();
    }
}

/// Adds `"<key>":"1"` as the last key of the `line`-th (0-based) line of `text`.
String withKeyInLine(const String & text, size_t line, std::string_view key_and_value)
{
    size_t begin = 0;
    for (size_t i = 0; i < line; ++i)
        begin = text.find('\n', begin) + 1;
    const size_t end = text.find('\n', begin);
    const size_t close = text.rfind('}', end);
    String out = text;
    out.insert(close, "," + String(key_and_value));
    return out;
}

String replaceOnce(String text, std::string_view from, std::string_view to)
{
    const size_t pos = text.find(from);
    EXPECT_NE(pos, String::npos) << from;
    if (pos != String::npos)
        text.replace(pos, from.size(), to);
    return text;
}

std::vector<String> splitLines(const String & text)
{
    std::vector<String> lines;
    size_t begin = 0;
    while (begin < text.size())
    {
        const size_t end = text.find('\n', begin);
        lines.push_back(text.substr(begin, end - begin));
        begin = end + 1;
    }
    return lines;
}
}

CAS_BATTERY_COVERS(FoldStats);

TEST(CASFormatBattery, FoldStats)
{
    const FoldStats stats = fullStats();
    runFormatBattery({FormatId::FoldStats,
        [&] { return sealObject(FormatId::FoldStats, encodeFoldStats(stats)); },
        [](std::string_view s) { decodeFoldStats(std::string(openObject(FormatId::FoldStats, s))); },
        goldenText()});
}

TEST(CASFoldStatsFormat, RegistryRow)
{
    EXPECT_EQ(static_cast<uint16_t>(FormatId::FoldStats), 27);
    const FormatTraits & traits = traitsFor(FormatId::FoldStats);
    EXPECT_EQ(traits.type, "cas_fold_stats");
    EXPECT_EQ(traits.family, TextFamily::Control);
    EXPECT_EQ(traits.compression, CompressionPolicy::Always);
    EXPECT_EQ(traits.object_cap, traitsFor(FormatId::FoldSeal).object_cap);
    EXPECT_EQ(traits.line_cap, traitsFor(FormatId::FoldSeal).line_cap);
    EXPECT_EQ(storedSuffix(FormatId::FoldStats), ".zst");
    EXPECT_EQ(traitsForType("cas_fold_stats"), &traits);
}

TEST(CASFoldStatsFormat, PayloadSumsRoundTripInTheHead)
{
    const FoldStats full = decodeFoldStats(encodeFoldStats(fullStats()));
    EXPECT_EQ(full.head.blobs_referenced_payload_bytes, std::optional<uint64_t>(4096));
    EXPECT_EQ(full.head.blob_references_payload_bytes, std::optional<uint64_t>(9000));
    EXPECT_EQ(full.head.manifests_owned, std::optional<uint64_t>(11));
    EXPECT_EQ(full.head.manifests_owned_stored_bytes, std::optional<uint64_t>(2200));
    EXPECT_EQ(full.head.inline_files, std::optional<uint64_t>(0)) << "a known zero stays a zero";
    EXPECT_EQ(full.head.inline_payload_bytes, std::optional<uint64_t>(0));

    FoldStats partial = fullStats();
    partial.head.manifests_owned.reset();
    partial.head.inline_payload_bytes.reset();
    const String text = encodeFoldStats(partial);
    EXPECT_EQ(text.find("\"manifests_owned\""), String::npos) << "an unset figure has no key";
    EXPECT_EQ(text.find("\"inline_payload_bytes\""), String::npos);
    const FoldStats back = decodeFoldStats(text);
    EXPECT_EQ(back.head.manifests_owned, std::nullopt);
    EXPECT_EQ(back.head.inline_payload_bytes, std::nullopt);
    EXPECT_EQ(back.head.manifests_owned_stored_bytes, std::optional<uint64_t>(2200));
    EXPECT_EQ(back, partial);
}

TEST(CASFoldStatsFormat, GoldenBodyIsByteExact)
{
    EXPECT_EQ(encodeFoldStats(fullStats()), goldenText());
}

TEST(CASFoldStatsFormat, RoundTripsEveryField)
{
    const FoldStats in = fullStats();
    const FoldStats out = decodeFoldStats(encodeFoldStats(in));
    EXPECT_EQ(out, in);
    EXPECT_TRUE(out.is_complete);
}

TEST(CASFoldStatsFormat, RoundTripsExtremeValuesAndAnEscapedServerRootId)
{
    FoldStats in = fullStats();
    in.head.generation = kMax;
    in.head.attempt = kMax;
    in.head.seal_checksum = UInt128{kMax} << 64 | UInt128{kMax};
    in.head.blobs_condemned_stored_bytes = kMax;
    in.head.server_root_id = "a\"b\\c\x01 \xE2\x82\xAC";
    in.shards = {{0, 0, 0}, {kMax, kMax, kMax}};
    EXPECT_EQ(decodeFoldStats(encodeFoldStats(in)), in);
}

TEST(CASFoldStatsFormat, ZeroIsWrittenAndAbsentIsNotWritten)
{
    FoldStats in = fullStats();
    in.head.namespaces_removing = std::nullopt;
    in.head.blobs_condemned = 0;
    in.shards[1].blob_references = std::nullopt;
    const String text = encodeFoldStats(in);

    EXPECT_EQ(text.find("namespaces_removing"), String::npos);
    EXPECT_NE(text.find("\"blobs_condemned\":\"0\""), String::npos);
    EXPECT_NE(text.find("{\"shard\":\"1\",\"blobs_referenced\":\"40\"}"), String::npos);

    const FoldStats out = decodeFoldStats(text);
    EXPECT_FALSE(out.head.namespaces_removing.has_value());
    EXPECT_EQ(out.head.blobs_condemned, 0u);
    EXPECT_FALSE(out.shards[1].blob_references.has_value());
    EXPECT_EQ(out, in);
}

/// An object written before `oldest_removing_round` existed has no such key: it decodes as unknown, not 0.
TEST(CASFoldStatsFormat, ObjectWithoutOldestRemovingRoundDecodesItAsUnknown)
{
    const String old_text = replaceOnce(goldenText(), "\"oldest_removing_round\":\"9\",", "");
    ASSERT_EQ(old_text.find("oldest_removing_round"), String::npos);
    const FoldStats out = decodeFoldStats(old_text);
    EXPECT_FALSE(out.head.oldest_removing_round.has_value());
    EXPECT_EQ(out.head.namespaces_removing, 2u);
}

/// A reader that predates `oldest_removing_round` sees its key as an unknown one; renaming the key models it.
TEST(CASFoldStatsFormat, AReaderThatDoesNotKnowOldestRemovingRoundSkipsIt)
{
    const String as_seen_by_old_reader = replaceOnce(goldenText(), "\"oldest_removing_round\"", "\"unknown_to_the_old_reader\"");
    FoldStats expected = fullStats();
    expected.head.oldest_removing_round.reset();
    EXPECT_EQ(decodeFoldStats(as_seen_by_old_reader), expected);
}

TEST(CASFoldStatsFormat, MissingFieldsDecodeAsNulloptNotZero)
{
    FoldStats in;
    in.head.generation = 1;
    in.head.attempt = 1;
    in.head.round = 1;
    in.head.written_at_ms = 1;
    in.head.server_root_id = "s";
    in.shards = {{0, std::nullopt, std::nullopt}};
    in.is_complete = true;

    const FoldStats out = decodeFoldStats(encodeFoldStats(in));
    EXPECT_FALSE(out.head.namespaces_live.has_value());
    EXPECT_FALSE(out.head.blobs_condemned.has_value());
    EXPECT_FALSE(out.head.oldest_candidate_condemn_round.has_value());
    EXPECT_FALSE(out.head.blobs_referenced.has_value());
    EXPECT_FALSE(out.head.blob_references.has_value());
    EXPECT_FALSE(out.shards[0].blobs_referenced.has_value());
    EXPECT_FALSE(out.shards[0].blob_references.has_value());
    EXPECT_EQ(out, in);
}

TEST(CASFoldStatsFormat, UnknownKeyIsSkippedOnHeadShardAndTerminator)
{
    const String base = goldenText();
    /// Line 0 is the header, 1 the head, 2 and 3 the shards, 4 `head_end`, 5 the trailer.
    for (const size_t line : {size_t{1}, size_t{2}, size_t{3}, size_t{4}, size_t{5}})
    {
        const String extended = withKeyInLine(base, line, "\"future_key\":\"42\"");
        EXPECT_EQ(decodeFoldStats(extended), fullStats()) << "unknown key on line " << line;
    }
    EXPECT_EQ(decodeFoldStatsHead(withKeyInLine(base, 1, "\"future_key\":{\"a\":[1,2]}")), fullHead());
}

TEST(CASFoldStatsFormat, UnknownCriticalKeyIsRefusedAsAFutureFormat)
{
    expectCode(DB::ErrorCodes::UNKNOWN_FORMAT_VERSION,
        [&] { decodeFoldStats(withKeyInLine(goldenText(), 1, "\"!must_understand\":\"1\"")); });
}

TEST(CASFoldStatsFormat, DuplicateKeyIsCorrupted)
{
    expectCode(DB::ErrorCodes::CORRUPTED_DATA,
        [&] { decodeFoldStats(withKeyInLine(goldenText(), 1, "\"round\":\"13\"")); });
}

TEST(CASFoldStatsFormat, HeadMissingAnIdentityFieldIsCorrupted)
{
    for (const std::string_view field : {
             std::string_view{"\"generation\":\"7\","}, std::string_view{"\"attempt\":\"3\","},
             std::string_view{"\"seal_checksum\":\"00000000000000000000000000abcdef\","},
             std::string_view{"\"round\":\"12\","}, std::string_view{"\"written_at_ms\":\"1700000000000\","},
             std::string_view{"\"gc_id\":\"00000000000000000000000000000011\","},
             std::string_view{"\"server_root_id\":\"srv1\","}})
    {
        const String broken = replaceOnce(goldenText(), field, "");
        expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(broken); });
        expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStatsHead(broken); });
    }
}

TEST(CASFoldStatsFormat, ShardLineProblemsAreCorrupted)
{
    const String base = goldenText();
    /// `head_end` disagrees with the shard lines.
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(replaceOnce(base, "{\"head_end\":2}", "{\"head_end\":3}")); });
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(replaceOnce(base, "{\"head_end\":2}", "{\"head_end\":1}")); });
    /// A shard line without its number.
    expectCode(DB::ErrorCodes::CORRUPTED_DATA,
        [&] { decodeFoldStats(replaceOnce(base, "{\"shard\":\"1\",", "{")); });
    /// Shard numbers repeat or descend.
    expectCode(DB::ErrorCodes::CORRUPTED_DATA,
        [&] { decodeFoldStats(replaceOnce(base, "{\"shard\":\"1\"", "{\"shard\":\"0\"")); });
    expectCode(DB::ErrorCodes::CORRUPTED_DATA,
        [&] { decodeFoldStats(replaceOnce(replaceOnce(base, "{\"shard\":\"0\"", "{\"shard\":\"5\""), "{\"shard\":\"1\"", "{\"shard\":\"2\"")); });
    /// A count that is not a decimal string.
    expectCode(DB::ErrorCodes::CORRUPTED_DATA,
        [&] { decodeFoldStats(replaceOnce(base, "\"blobs_referenced\":\"60\"", "\"blobs_referenced\":\"6x\"")); });
}

TEST(CASFoldStatsFormat, TrailerAndTailProblemsAreCorrupted)
{
    const String base = goldenText();
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(replaceOnce(base, "{\"n\":0}", "{\"n\":1}")); });
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(base + "{\"n\":0}\n"); });
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(base + "garbage"); });
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(replaceOnce(base, "{\"n\":0}\n", "")); });
}

TEST(CASFoldStatsFormat, HeadOnlyDecodeOfAFullObject)
{
    EXPECT_EQ(decodeFoldStatsHead(goldenText()), fullHead());
}

TEST(CASFoldStatsFormat, HeadOnlyDecodeReadsNothingPastTheHeadLine)
{
    const String head_only = currentFormatHeader("cas_fold_stats") + String(kGoldenBody.substr(0, kGoldenBody.find('\n') + 1));
    EXPECT_EQ(decodeFoldStatsHead(head_only), fullHead());
    EXPECT_EQ(decodeFoldStatsHead(head_only + "not json at all\n"), fullHead());
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(head_only); });
}

TEST(CASFoldStatsFormat, HeadOnlyDecodeChecksTheHeader)
{
    expectCode(DB::ErrorCodes::CORRUPTED_DATA,
        [&] { decodeFoldStatsHead(replaceOnce(goldenText(), "cas_fold_stats", "cas_fold_seal")); });
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStatsHead(""); });
}

/// A later build adds life lines after `head_end`. A build of today must decode that object and skip them.
TEST(CASFoldStatsFormat, TodaysDecoderSkipsLifeLinesOfALaterBuild)
{
    const String life_lines =
        "{\"life\":\"00000000000000000000000000000001\",\"manifests\":\"3\",\"files\":\"9\"}\n"
        "{\"life\":\"00000000000000000000000000000002\",\"manifests\":\"0\",\"unknown_next\":{\"x\":1}}\n"
        "{\"n\":2}\n";
    const String later = replaceOnce(goldenText(), "{\"n\":0}\n", life_lines);

    EXPECT_EQ(decodeFoldStats(later), fullStats());
    EXPECT_EQ(decodeFoldStatsHead(later), fullHead());

    /// The count in the trailer is still checked against the life lines.
    expectCode(DB::ErrorCodes::CORRUPTED_DATA,
        [&] { decodeFoldStats(replaceOnce(later, "{\"n\":2}", "{\"n\":3}")); });
    /// And a cut object does not pass for a complete one.
    expectCode(DB::ErrorCodes::CORRUPTED_DATA,
        [&] { decodeFoldStats(later.substr(0, later.find("{\"n\":2}"))); });
}

/// What today writes after `head_end` is the empty life section of the full layout, so a later build that
/// reads life lines until `{"n":...}` reads this object as one with no lives.
TEST(CASFoldStatsFormat, TodaysObjectEndsWithAnEmptyLifeSection)
{
    const std::vector<String> lines = splitLines(encodeFoldStats(fullStats()));
    ASSERT_GE(lines.size(), 2u);
    EXPECT_EQ(lines[lines.size() - 2], "{\"head_end\":2}");
    EXPECT_EQ(lines[lines.size() - 1], "{\"n\":0}");
}

TEST(CASFoldStatsFormat, EncoderRefusesAnIncompleteSnapshotAndUnorderedShards)
{
    FoldStats head_only;
    head_only.head = fullHead();
    head_only.is_complete = false;
    expectCode(DB::ErrorCodes::BAD_ARGUMENTS, [&] { encodeFoldStats(head_only); });

    FoldStats repeated = fullStats();
    repeated.shards = {{1, 1, 1}, {1, 2, 2}};
    expectCode(DB::ErrorCodes::BAD_ARGUMENTS, [&] { encodeFoldStats(repeated); });

    FoldStats descending = fullStats();
    descending.shards = {{2, 1, 1}, {1, 2, 2}};
    expectCode(DB::ErrorCodes::BAD_ARGUMENTS, [&] { encodeFoldStats(descending); });
}

TEST(CASFoldStatsFormat, LineCapRefusesBeforeProducingBytes)
{
    const FoldStatsCaps caps = foldStatsCaps();
    EXPECT_EQ(caps.line_cap, traitsFor(FormatId::FoldStats).line_cap);

    FoldStats stats = fullStats();
    stats.head.server_root_id = String(caps.line_cap, 'x');
    String produced;
    expectCode(DB::ErrorCodes::LIMIT_EXCEEDED, [&] { produced = encodeFoldStats(stats); });
    EXPECT_TRUE(produced.empty());

    /// The same id at exactly the cap minus the fixed part of the head still fits.
    stats.head.server_root_id = "s";
    const size_t head_without_id = splitLines(encodeFoldStats(stats))[1].size() - 1;
    stats.head.server_root_id = String(caps.line_cap - head_without_id, 'x');
    EXPECT_EQ(splitLines(encodeFoldStats(stats))[1].size(), caps.line_cap);
    stats.head.server_root_id.push_back('x');
    expectCode(DB::ErrorCodes::LIMIT_EXCEEDED, [&] { encodeFoldStats(stats); });
}

TEST(CASFoldStatsFormat, ObjectCapIsInclusive)
{
    const uint64_t cap = foldStatsCaps().object_cap;
    EXPECT_EQ(cap, traitsFor(FormatId::FoldStats).object_cap);
    EXPECT_NO_THROW(checkFoldStatsObjectBytes(cap));
    expectCode(DB::ErrorCodes::LIMIT_EXCEEDED, [&] { checkFoldStatsObjectBytes(cap + 1); });
}

TEST(CASFoldStatsFormat, DecoderRefusesALineOverTheCap)
{
    const uint64_t line_cap = foldStatsCaps().line_cap;
    const String huge_shard = "{\"shard\":\"0\",\"pad\":\"" + String(line_cap, 'x') + "\"}\n";
    const String body = replaceOnce(goldenText(), "{\"shard\":\"0\",\"blobs_referenced\":\"60\",\"blob_references\":\"150\"}\n", huge_shard);
    expectCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { decodeFoldStats(body); });
}

/// The widest lines, measured through the real encoder at 20-digit values. The head is also measured
/// with the longest valid `server_root_id`, escaped at its worst.
TEST(CASFoldStatsFormat, WidestLinesFitTheLineCapAndAreMeasured)
{
    FoldStats widest;
    widest.head.generation = kMax;
    widest.head.attempt = kMax;
    widest.head.seal_checksum = UInt128{kMax} << 64 | UInt128{kMax};
    widest.head.round = kMax;
    widest.head.written_at_ms = kMax;
    widest.head.gc_id = UInt128{kMax} << 64 | UInt128{kMax};
    widest.head.server_root_id = String(255, '\x01');   /// escapes to six bytes per character
    for (auto * count : {&widest.head.namespaces_live, &widest.head.namespaces_creating, &widest.head.namespaces_removing,
                         &widest.head.namespaces_stuck_removing, &widest.head.oldest_removing_round, &widest.head.namespaces_held, &widest.head.server_roots_live,
                         &widest.head.server_roots_fenced, &widest.head.ref_log_objects, &widest.head.blobs_condemned,
                         &widest.head.blobs_condemned_stored_bytes, &widest.head.oldest_candidate_condemn_round,
                         &widest.head.blobs_referenced, &widest.head.blob_references, &widest.head.blobs_referenced_payload_bytes,
                         &widest.head.blob_references_payload_bytes, &widest.head.manifests_owned,
                         &widest.head.manifests_owned_stored_bytes, &widest.head.inline_files, &widest.head.inline_payload_bytes})
        *count = kMax;
    widest.shards = {{kMax, kMax, kMax}};
    widest.is_complete = true;

    const std::vector<String> lines = splitLines(encodeFoldStats(widest));
    ASSERT_EQ(lines.size(), 5u);
    const uint64_t head_bytes = lines[1].size();
    const uint64_t shard_bytes = lines[2].size();
    const uint64_t line_cap = foldStatsCaps().line_cap;
    EXPECT_LE(head_bytes, line_cap);
    EXPECT_LE(shard_bytes, line_cap);
    RecordProperty("widest_head_bytes", std::to_string(head_bytes));
    RecordProperty("widest_shard_line_bytes", std::to_string(shard_bytes));
    std::cout << "fold_stats widest head: " << head_bytes << " bytes (server_root_id of 255 escaped bytes), widest shard line: "
              << shard_bytes << " bytes, line cap: " << line_cap << '\n';
    EXPECT_EQ(decodeFoldStats(encodeFoldStats(widest)), widest);
}
