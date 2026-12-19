#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Common/Exception.h>

#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>

namespace DB
{
namespace ErrorCodes
{
    extern const int UNKNOWN_FORMAT_VERSION;
    extern const int LOGICAL_ERROR;
}
}

namespace DB::Cas
{

namespace
{

/// Generation-1 baseline for every class. A future format change appends to that class's own array and
/// bumps `G_BUILD`: additive changes use the previous reader floor, while breaking changes use the
/// new generation as the floor. Existing entries are immutable history. Every class currently shares
/// this baseline; a class that outgrows it gets its own named array again, the way the pre-reset
/// history once had.
constexpr FormatChangePoint BASELINE[] = {{1, 1}};

/// Generation 2 adds the committed-owner move; a log carrying one is unreadable to a generation-1 reader.
/// Generation 3 adds the forward-linked tombstone and the sparse backlink.
constexpr FormatChangePoint REF_LOG_HISTORY[] = {{1, 1}, {2, 2}, {3, 3}};
/// Generation 3 reduces `_ckpt` to `life_epoch` and `checkpoint_snapshot_id`; an older reader would take
/// the missing `committed_through` for an empty frontier.
constexpr FormatChangePoint REF_CKPT_HISTORY[] = {{1, 1}, {3, 3}};
/// Born at generation 4: an older reader has no such object to read.
constexpr FormatChangePoint BLOB_INTENT_HISTORY[] = {{4, 4}};
/// `encodeRefLogTxn` and `encodeRefCkpt` stamp `G_REF_CHAIN` on what generation 3 introduced; the
/// histories must say the same.
static_assert(REF_LOG_HISTORY[std::size(REF_LOG_HISTORY) - 1].min_reader == G_REF_CHAIN);
static_assert(REF_LOG_HISTORY[std::size(REF_LOG_HISTORY) - 1].generation <= G_BUILD);
static_assert(REF_CKPT_HISTORY[std::size(REF_CKPT_HISTORY) - 1].min_reader == G_REF_CHAIN);
static_assert(REF_CKPT_HISTORY[std::size(REF_CKPT_HISTORY) - 1].generation <= G_BUILD);

}

std::span<const FormatChangePoint> changePoints(FormatId id)
{
    switch (id)
    {
        case FormatId::RefLog:
            return REF_LOG_HISTORY;
        case FormatId::RefCkpt:
            return REF_CKPT_HISTORY;
        case FormatId::BlobIntent:
            return BLOB_INTENT_HISTORY;
        case FormatId::RefSnapshot:
        case FormatId::RefCatalog:
        case FormatId::GcMaintenanceState:
        case FormatId::PoolMeta:
        case FormatId::MountLease:
        case FormatId::Blob:
        case FormatId::GcState:
        case FormatId::Roster:
        case FormatId::GcOutcomes:
        case FormatId::PartManifest:
        case FormatId::RunFile:
        case FormatId::FoldSeal:
        case FormatId::Owner:
        case FormatId::ServerEpoch:
        case FormatId::BlobMeta:
        case FormatId::GcHeartbeat:
        case FormatId::FoldStats:
            return BASELINE;
    }
    throw Exception(ErrorCodes::LOGICAL_ERROR, "CasFormat: unknown FormatId {}", static_cast<int>(id));
}

uint32_t currentWriterVersion()
{
    return G_BUILD;
}

uint32_t currentCompatibilityVersion()
{
    return G_WRITE_FLOOR;
}

namespace
{
std::atomic<uint32_t> read_ceiling_override{0};
}

void setReadCeilingForTest(std::optional<uint32_t> ceiling)
{
    read_ceiling_override.store(ceiling.value_or(0));
}

uint32_t currentReadCeiling()
{
    const uint32_t override_ceiling = read_ceiling_override.load();
    return override_ceiling ? override_ceiling : G_BUILD;
}

void checkCompatibility(uint32_t compatibility_version, std::string_view what)
{
    const uint32_t ceiling = currentReadCeiling();
    if (compatibility_version > ceiling)
        throw Exception(ErrorCodes::UNKNOWN_FORMAT_VERSION,
            "CAS {}: object requires reader generation {} but this build supports at most {}",
            what, compatibility_version, ceiling);
}

namespace
{
constexpr uint64_t kKiB = 1024;
constexpr uint64_t kMiB = 1024 * 1024;

/// Caps are 100-1000x above realistic sizes; hitting one indicates a corrupt object or protocol bug.
/// `RefLog` and `RefSnapshot` objects are read whole, so their 64 MiB decompressed object cap
/// accommodates the JSON-inflated removal-class transaction and full snapshot. Their codecs
/// independently enforce the existing `ref_txn_max_bytes` (20 MiB) and 64 MiB removal/snapshot budgets
/// before sealing.
///
/// Their `line_cap` intentionally equals `object_cap`. A smaller per-line limit would add no memory
/// protection to a whole-read format, while creating a write/read split: admission measures the whole
/// transaction against the object budget, so a large individual ref payload could be accepted on
/// write and rejected on decode, leaving a persisted ref object that cannot be read. The line cap is
/// instead meaningful for streaming formats, where it bounds the resident O(line) record. Matching
/// `line_cap` to `object_cap` lets any individually valid record consume the available object budget.
///
/// Compression is per type and deterministic, with no size threshold. `Always` types can grow large
/// and use a `.zst` key suffix; `PinnedRaw` types need stable bytes for adoption; `Never` types are
/// small raw singletons.
constexpr FormatTraits TRAITS[] =
{
    {FormatId::Blob,         "cas_blob",          TextFamily::PayloadHybrid, CompressionPolicy::Never,     256,        256},
    {FormatId::BlobMeta,     "cas_blob_meta",     TextFamily::Control,       CompressionPolicy::Never,     1 * kMiB,   64 * kKiB},
    {FormatId::PoolMeta,     "cas_pool_meta",     TextFamily::Control,       CompressionPolicy::Never,     1 * kMiB,   64 * kKiB},
    {FormatId::RefLog,       "cas_ref_log",       TextFamily::Control,       CompressionPolicy::Always,    64 * kMiB,  64 * kMiB},
    {FormatId::RefSnapshot,  "cas_ref_snap",      TextFamily::Control,       CompressionPolicy::Always,    64 * kMiB,  64 * kMiB},
    /// `cas_ref_ckpt` is a small mutable singleton read by a point GET on every recovery and on
    /// every cleanup decision, so its caps are deliberately TIGHT (64 KiB / 4 KiB rather than the
    /// megabyte scale its Control-family siblings use): nothing legitimate approaches them, and the cap
    /// is the first thing that fires if a foreign object ever lands at the key. Raw (`Never`): a small
    /// singleton, re-encoded whole on every write.
    {FormatId::RefCkpt,      "cas_ref_ckpt",      TextFamily::Control,       CompressionPolicy::Never,     64 * kKiB,  4 * kKiB},
    /// `cas_ref_catalog` (INV-3): one object for the whole pool, token-CAS like `gc/state`, read on
    /// every fold round and every recovery. Raw (`Never`): the admission gate measures
    /// `encodeRefCatalog`'s own output directly, so a compressed size would answer the wrong question. The object cap is the fold-seal's own 256 MiB (predicate (2) of the
    /// additive admission check bounds it further via the entry count); the line cap is tight (4 KiB)
    /// because one entry's record is ordinarily small -- but not always small enough: a namespace or
    /// `server_root_id` near their own byte bounds, worst-case escaped, can push a single line past
    /// 4 KiB, and `encodeRefCatalog` REFUSES that entry (`LIMIT_EXCEEDED`, `CasRefCatalogFormat.cpp`'s
    /// `checkLineBytes`) rather than writing an object no reader could later decode.
    {FormatId::RefCatalog,   "cas_ref_catalog",   TextFamily::Control,       CompressionPolicy::Never,     256 * kMiB, 4 * kKiB},
    {FormatId::GcMaintenanceState, "cas_gc_maintenance_state", TextFamily::Control, CompressionPolicy::Never, 512 * kKiB, 512 * kKiB},
    {FormatId::BlobIntent,   "cas_blob_intent",   TextFamily::Control,       CompressionPolicy::PinnedRaw, 4 * kKiB,   1 * kKiB},
    {FormatId::PartManifest, "cas_part_manifest", TextFamily::PayloadHybrid, CompressionPolicy::Always,    256 * kMiB, 64 * kKiB},
    {FormatId::RunFile,      "cas_run",           TextFamily::RecordStream,  CompressionPolicy::PinnedRaw, 0,          4 * kKiB},
    {FormatId::FoldSeal,     "cas_fold_seal",     TextFamily::Control,       CompressionPolicy::PinnedRaw, 256 * kMiB, 64 * kKiB},
    {FormatId::FoldStats,    "cas_fold_stats",    TextFamily::Control,       CompressionPolicy::Always,    256 * kMiB, 64 * kKiB},
    {FormatId::GcState,      "cas_gc_state",      TextFamily::Control,       CompressionPolicy::Never,     1 * kMiB,   64 * kKiB},
    {FormatId::GcHeartbeat,  "cas_gc_hb",         TextFamily::Control,       CompressionPolicy::Never,     1 * kMiB,   64 * kKiB},
    {FormatId::GcOutcomes,   "cas_gc_outcomes",   TextFamily::Control,       CompressionPolicy::Always,    256 * kMiB, 64 * kKiB},
    {FormatId::Owner,        "cas_owner",         TextFamily::Control,       CompressionPolicy::Never,     1 * kMiB,   64 * kKiB},
    {FormatId::ServerEpoch,  "cas_epoch",         TextFamily::Control,       CompressionPolicy::Never,     1 * kMiB,   64 * kKiB},
    {FormatId::MountLease,   "cas_mount_lease",   TextFamily::Control,       CompressionPolicy::Never,     1 * kMiB,   64 * kKiB},
};
}

uint64_t casMaxStoredObjectBytes()
{
    static const uint64_t bound = []
    {
        uint64_t largest_uncompressed = 0;
        for (const FormatTraits & t : TRAITS)
            largest_uncompressed = std::max(largest_uncompressed, t.object_cap);
        return static_cast<uint64_t>(ZSTD_compressBound(largest_uncompressed));
    }();
    return bound;
}

const FormatTraits & traitsFor(FormatId id)
{
    for (const FormatTraits & t : TRAITS)
        if (t.id == id)
            return t;
    throw Exception(ErrorCodes::LOGICAL_ERROR, "CasFormat: no traits for FormatId {} (reserved?)", static_cast<uint16_t>(id));
}

const FormatTraits * traitsForType(std::string_view type)
{
    for (const FormatTraits & t : TRAITS)
        if (t.type == type)
            return &t;
    return nullptr;
}

std::span<const FormatId> allRegisteredFormatIds()
{
    static const auto ids = []
    {
        std::array<FormatId, std::size(TRAITS)> out{};
        for (size_t i = 0; i < std::size(TRAITS); ++i)
            out[i] = TRAITS[i].id;
        return out;
    }();
    return ids;
}

std::string_view storedSuffix(FormatId id)
{
    return traitsFor(id).compression == CompressionPolicy::Always ? ".zst" : "";
}

}
