#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldStatsFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasByteBudget.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Common/Exception.h>
#include <IO/ReadBufferFromMemory.h>

#include <algorithm>
#include <iterator>

namespace DB
{
namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int CORRUPTED_DATA;
    extern const int LIMIT_EXCEEDED;
}
}

namespace DB::Cas
{

namespace
{

namespace FoldStatsWire
{
    constexpr WireKey generation{"generation"};
    constexpr WireKey attempt{"attempt"};
    constexpr WireKey seal_checksum{"seal_checksum"};
    constexpr WireKey round{"round"};
    constexpr WireKey written_at_ms{"written_at_ms"};
    constexpr WireKey gc_id{"gc_id"};
    constexpr WireKey server_root_id{"server_root_id"};
    constexpr WireKey shard{"shard"};
    constexpr WireKey blobs_referenced{"blobs_referenced"};
    constexpr WireKey blob_references{"blob_references"};
    constexpr WireKey head_end{"head_end"};
}

/// The optional counts of the head line, in wire order. One table feeds the encoder and the decoder.
struct HeadCount
{
    WireKey key;
    std::optional<uint64_t> FoldStatsHead::* member;
};

constexpr HeadCount kHeadCounts[] =
{
    {WireKey{"namespaces_live"}, &FoldStatsHead::namespaces_live},
    {WireKey{"namespaces_creating"}, &FoldStatsHead::namespaces_creating},
    {WireKey{"namespaces_removing"}, &FoldStatsHead::namespaces_removing},
    {WireKey{"namespaces_stuck_removing"}, &FoldStatsHead::namespaces_stuck_removing},
    {WireKey{"oldest_removing_round"}, &FoldStatsHead::oldest_removing_round},
    {WireKey{"namespaces_held"}, &FoldStatsHead::namespaces_held},
    {WireKey{"server_roots_live"}, &FoldStatsHead::server_roots_live},
    {WireKey{"server_roots_fenced"}, &FoldStatsHead::server_roots_fenced},
    {WireKey{"ref_log_objects"}, &FoldStatsHead::ref_log_objects},
    {WireKey{"blobs_condemned"}, &FoldStatsHead::blobs_condemned},
    {WireKey{"blobs_condemned_stored_bytes"}, &FoldStatsHead::blobs_condemned_stored_bytes},
    {WireKey{"oldest_candidate_condemn_round"}, &FoldStatsHead::oldest_candidate_condemn_round},
    {WireKey{"blobs_referenced"}, &FoldStatsHead::blobs_referenced},
    {WireKey{"blob_references"}, &FoldStatsHead::blob_references},
    {WireKey{"blobs_referenced_payload_bytes"}, &FoldStatsHead::blobs_referenced_payload_bytes},
    {WireKey{"blob_references_payload_bytes"}, &FoldStatsHead::blob_references_payload_bytes},
    {WireKey{"manifests_owned"}, &FoldStatsHead::manifests_owned},
    {WireKey{"manifests_owned_stored_bytes"}, &FoldStatsHead::manifests_owned_stored_bytes},
    {WireKey{"inline_files"}, &FoldStatsHead::inline_files},
    {WireKey{"inline_payload_bytes"}, &FoldStatsHead::inline_payload_bytes},
};

void writeOptionalU64(CasJsonWriter & out, WireKey key, const std::optional<uint64_t> & value, bool & first)
{
    if (value)
        writeU64StringField(out, key, *value, first);
}

[[noreturn]] void throwCorrupted(std::string_view what)
{
    throw Exception(ErrorCodes::CORRUPTED_DATA, "CAS fold stats: {}", what);
}

void requireLineEnd(ReadBufferFromMemory & line_in, std::string_view what)
{
    if (!line_in.eof())
        throwCorrupted(what);
}

/// The identity fields have no "unknown": a head that lacks one cannot be bound to a seal.
enum IdentityField : uint8_t
{
    GenerationSeen = 1,
    AttemptSeen = 2,
    SealChecksumSeen = 4,
    RoundSeen = 8,
    WrittenAtSeen = 16,
    GcIdSeen = 32,
    ServerRootIdSeen = 64,
    AllIdentityFields = 127,
};

FoldStatsHead parseHeadLine(const String & line)
{
    ReadBufferFromMemory in(line.data(), line.size());
    JsonObjectReader r(in, "fold stats head");
    FoldStatsHead head;
    uint8_t seen = 0;
    String key;
    while (r.nextKey(key))
    {
        if (key == FoldStatsWire::generation) { head.generation = r.readU64String(); seen |= GenerationSeen; }
        else if (key == FoldStatsWire::attempt) { head.attempt = r.readU64String(); seen |= AttemptSeen; }
        else if (key == FoldStatsWire::seal_checksum) { head.seal_checksum = r.readHex128(); seen |= SealChecksumSeen; }
        else if (key == FoldStatsWire::round) { head.round = r.readU64String(); seen |= RoundSeen; }
        else if (key == FoldStatsWire::written_at_ms) { head.written_at_ms = r.readU64String(); seen |= WrittenAtSeen; }
        else if (key == FoldStatsWire::gc_id) { head.gc_id = r.readHex128(); seen |= GcIdSeen; }
        else if (key == FoldStatsWire::server_root_id) { head.server_root_id = r.readString(); seen |= ServerRootIdSeen; }
        else
        {
            const auto * count = std::find_if(std::begin(kHeadCounts), std::end(kHeadCounts),
                [&](const HeadCount & c) { return key == c.key; });
            if (count != std::end(kHeadCounts))
                head.*(count->member) = r.readU64String();
            else
                r.skipUnknown(key);
        }
    }
    requireLineEnd(in, "junk after the head line");
    if (seen != AllIdentityFields)
        throwCorrupted("the head line lacks an identity field");
    return head;
}

struct ShardSectionLine
{
    std::optional<FoldStatsShard> shard;
    std::optional<uint64_t> head_end;
};

ShardSectionLine parseShardSectionLine(const String & line)
{
    ReadBufferFromMemory in(line.data(), line.size());
    JsonObjectReader r(in, "fold stats shard");
    FoldStatsShard shard;
    bool has_shard = false;
    ShardSectionLine out;
    String key;
    while (r.nextKey(key))
    {
        if (key == FoldStatsWire::shard) { shard.shard = r.readU64String(); has_shard = true; }
        else if (key == FoldStatsWire::blobs_referenced) shard.blobs_referenced = r.readU64String();
        else if (key == FoldStatsWire::blob_references) shard.blob_references = r.readU64String();
        else if (key == FoldStatsWire::head_end) out.head_end = r.readU64Number();
        else r.skipUnknown(key);
    }
    requireLineEnd(in, "junk after a shard line");
    if (out.head_end && has_shard)
        throwCorrupted("a line is both a shard line and the head terminator");
    if (has_shard)
        out.shard = shard;
    else if (!out.head_end)
        throwCorrupted("a line before head_end is neither a shard line nor the terminator");
    return out;
}

}

FoldStatsCaps foldStatsCaps()
{
    const FormatTraits & t = traitsFor(FormatId::FoldStats);
    return FoldStatsCaps{.line_cap = t.line_cap, .object_cap = t.object_cap};
}

void checkFoldStatsObjectBytes(uint64_t encoded_bytes)
{
    const uint64_t object_cap = foldStatsCaps().object_cap;
    if (!fitsObjectCap(encoded_bytes, /*entries_reservation*/0, object_cap))
        throw Exception(ErrorCodes::LIMIT_EXCEEDED,
            "CAS fold stats: the object encodes to {} bytes, over the {}-byte object cap",
            encoded_bytes, object_cap);
}

void forEachFoldStatsCount(
    const FoldStatsHead & head, const std::function<void(std::string_view, const std::optional<uint64_t> &)> & f)
{
    for (const HeadCount & count : kHeadCounts)
        f(count.key.text, head.*(count.member));
}

String encodeFoldStats(const FoldStats & stats)
{
    if (!stats.is_complete)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "CAS fold stats: a head-only snapshot cannot be encoded");
    for (size_t i = 1; i < stats.shards.size(); ++i)
        if (stats.shards[i - 1].shard >= stats.shards[i].shard)
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "CAS fold stats: shard {} follows shard {}; shards must be strictly ascending",
                stats.shards[i].shard, stats.shards[i - 1].shard);

    const uint64_t line_cap = foldStatsCaps().line_cap;
    CasJsonWriter out(256 + 128 * stats.shards.size());
    size_t line_start = 0;

    const auto closeLine = [&](std::string_view what)
    {
        const uint64_t bytes = out.size() - line_start;
        if (!fitsLineCap(bytes, line_cap))
            throw Exception(ErrorCodes::LIMIT_EXCEEDED,
                "CAS fold stats: the {} line encodes to {} bytes, over the {}-byte line cap", what, bytes, line_cap);
        writeChar('\n', out);
        line_start = out.size();
    };

    writeHeaderLine(out, FormatId::FoldStats);
    line_start = out.size();

    {
        const FoldStatsHead & head = stats.head;
        bool first = true;
        writeU64StringField(out, FoldStatsWire::generation, head.generation, first);
        writeU64StringField(out, FoldStatsWire::attempt, head.attempt, first);
        writeHex128Field(out, FoldStatsWire::seal_checksum, head.seal_checksum, first);
        writeU64StringField(out, FoldStatsWire::round, head.round, first);
        writeU64StringField(out, FoldStatsWire::written_at_ms, head.written_at_ms, first);
        writeHex128Field(out, FoldStatsWire::gc_id, head.gc_id, first);
        writeStringField(out, FoldStatsWire::server_root_id, head.server_root_id, first);
        for (const HeadCount & count : kHeadCounts)
            writeOptionalU64(out, count.key, head.*(count.member), first);
        closeObject(out, first);
        closeLine("head");
    }

    for (const FoldStatsShard & shard : stats.shards)
    {
        bool first = true;
        writeU64StringField(out, FoldStatsWire::shard, shard.shard, first);
        writeOptionalU64(out, FoldStatsWire::blobs_referenced, shard.blobs_referenced, first);
        writeOptionalU64(out, FoldStatsWire::blob_references, shard.blob_references, first);
        closeObject(out, first);
        closeLine("shard");
    }

    {
        bool first = true;
        writeKey(out, FoldStatsWire::head_end, first);
        writeIntText(stats.shards.size(), out);
        closeObject(out, first);
        closeLine("head_end");
    }

    /// The life section of the full layout, empty: a later build that writes life lines reads this
    /// object as one without lives.
    const size_t trailer_start = out.size();
    writeTrailerLine(out, 0);
    if (!fitsLineCap(out.size() - trailer_start - 1, line_cap))
        throw Exception(ErrorCodes::LIMIT_EXCEEDED, "CAS fold stats: the trailer line is over the line cap");

    String text = std::move(out).take();
    checkFoldStatsObjectBytes(text.size());
    return text;
}

FoldStatsHead decodeFoldStatsHead(std::string_view data)
{
    ReadBufferFromMemory in(data.data(), data.size());
    expectHeaderLine(in, FormatId::FoldStats);
    const String line = readLine(in, foldStatsCaps().line_cap, "fold stats");
    return parseHeadLine(line);
}

FoldStats decodeFoldStats(std::string_view data)
{
    ReadBufferFromMemory in(data.data(), data.size());
    expectHeaderLine(in, FormatId::FoldStats);
    const uint64_t line_cap = foldStatsCaps().line_cap;

    FoldStats stats;
    stats.head = parseHeadLine(readLine(in, line_cap, "fold stats"));

    String line;
    while (true)
    {
        readLineInto(in, line, line_cap, "fold stats");
        const ShardSectionLine parsed = parseShardSectionLine(line);
        if (parsed.head_end)
        {
            if (*parsed.head_end != stats.shards.size())
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "CAS fold stats: head_end says {} shard lines, found {}", *parsed.head_end, stats.shards.size());
            break;
        }
        if (!stats.shards.empty() && stats.shards.back().shard >= parsed.shard->shard)
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "CAS fold stats: shard {} follows shard {}", parsed.shard->shard, stats.shards.back().shard);
        stats.shards.push_back(*parsed.shard);
    }

    /// The life section: lines this build does not know are skipped and only counted, up to the trailer.
    uint64_t life_lines = 0;
    while (true)
    {
        readLineInto(in, line, line_cap, "fold stats");
        ReadBufferFromMemory line_in(line.data(), line.size());
        JsonObjectReader r(line_in, "fold stats life section");
        std::optional<uint64_t> trailer;
        String key;
        while (r.nextKey(key))
        {
            if (key == "n")
                trailer = r.readU64Number();
            else
                r.skipUnknown(key);
        }
        requireLineEnd(line_in, "junk after a life-section line");
        if (!trailer)
        {
            ++life_lines;
            continue;
        }
        if (!in.eof())
            throwCorrupted("bytes after the trailer");
        if (*trailer != life_lines)
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "CAS fold stats: trailer count {} != {} life lines", *trailer, life_lines);
        break;
    }

    stats.is_complete = true;
    return stats;
}

}
