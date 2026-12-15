#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldStatsFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCatalogFormat.h>
#include <cstdint>
#include <span>
#include <vector>

namespace DB::Cas
{

/// Pure rules for the pool statistics object of a GC fold. No I/O and no clock: the caller passes
/// identity, time and ids.

/// True iff `head` describes the adopted seal: all three of generation, attempt and seal checksum match.
/// The pair alone is not an identity, because `attempt` restarts after a claim of a never-held lease.
bool isBoundTo(const FoldStatsHead & head, uint64_t generation, uint64_t attempt, const UInt128 & seal_checksum);

/// Sets the namespace counts of `head` from the catalog rows, as zeros when a state has no row, and
/// `oldest_removing_round`. A `Removing` row with round 0 leaves it unset: a drop that found no `gc/state` stamps 0,
/// which names no round, so the oldest is unknown rather than the round of another row.
void countCatalogStates(std::span<const CatalogEntry> entries, FoldStatsHead & head);

/// What the round did for one GC shard.
struct FoldStatsShardInput
{
    enum class Source : uint8_t
    {
        Reduced,   /// the round reduced the shard and counted `blobs_referenced` / `blob_references`
        NoRun,     /// the shard has no run in the parent seal, so nothing survives in it: zero
        Carried,   /// the shard's run was carried unread: its counts come from the parent object
    };

    Source source = Source::Carried;
    uint64_t blobs_referenced = 0;
    uint64_t blob_references = 0;
};

/// One fold's inputs, one per GC shard in shard order. `lost` after a failed append: a shorter list would put every later
/// shard at the wrong position, so the inputs are dropped and the statistics of the fold are unknown.
struct FoldStatsShardInputs
{
    std::vector<FoldStatsShardInput> inputs;
    bool lost = false;
};

/// Builds the object of the next fold. `shards` has one entry per GC shard, in shard order; `head`
/// supplies identity, time, ids and the counts the caller computed, and its two totals are overwritten.
///
/// A carried shard keeps the parent's line, and is unknown when the parent has no known line for it.
/// A parent that is null or not `is_complete` (a head-only snapshot) contributes nothing. Totals are
/// set only when every shard is known and the sums do not overflow.
FoldStats continueFrom(const FoldStats * parent, FoldStatsHead head, std::span<const FoldStatsShardInput> shards);

/// A snapshot that holds only a head, as a follower keeps it. It is not complete.
FoldStats headOnlySnapshot(FoldStatsHead head);

/// The checksum a statistics object names its seal by, over the seal's stored bytes.
UInt128 foldSealChecksum(std::string_view stored_bytes);

}
