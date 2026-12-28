#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldStatsFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasPartManifestFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCatalogFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>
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

/// The `Removing` rows of `entries` without cleanup evidence in `published_lives` whose removal started at least
/// `threshold_rounds` rounds before `round`, the round the figures are published for. Shared by the fold and the
/// rebuild, so both publish the same count for the same catalog and coverage.
uint64_t countStuckRemovals(std::span<const CatalogEntry> entries, const std::map<UInt128, RefLifeFoldState> & published_lives,
                            uint64_t round, uint64_t threshold_rounds);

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
/// supplies identity, time, ids and the figures the caller computed, including the pool totals, which it keeps as given.
///
/// A carried shard keeps the parent's line, and is unknown when the parent has no known line for it.
/// A parent that is null or not `is_complete` (a head-only snapshot) contributes nothing.
FoldStats continueFrom(const FoldStats * parent, FoldStatsHead head, std::span<const FoldStatsShardInput> shards);

/// A snapshot that holds only a head, as a follower keeps it. It is not complete.
FoldStats headOnlySnapshot(FoldStatsHead head);

/// The checksum a statistics object names its seal by, over the seal's stored bytes.
UInt128 foldSealChecksum(std::string_view stored_bytes);

/// Figures of one manifest object, or a sum of them.
struct ManifestFigures
{
    uint64_t manifests = 0;
    uint64_t stored_bytes = 0;
    uint64_t inline_files = 0;
    uint64_t inline_bytes = 0;
};

/// One manifest object: 1, its stored bytes, its `Inline` entries and their `ManifestEntry::size`.
ManifestFigures manifestFiguresOf(const PartManifest & body, uint64_t stored_bytes) noexcept;

/// Manifest figures a round added and removed, kept apart so each half stays unsigned.
struct ManifestSumsDelta
{
    ManifestFigures added;
    ManifestFigures removed;
    bool overflow = false;

    /// `sign > 0` adds to `added`, anything else to `removed`.
    void add(int sign, const ManifestFigures & figures) noexcept;
    void merge(const ManifestSumsDelta & other) noexcept;
};

/// Blob figures of a round, summed over its reduced shards.
struct BlobSumsDelta
{
    uint64_t blobs_referenced = 0;
    uint64_t prior_blobs_referenced = 0;
    uint64_t blob_references = 0;
    uint64_t prior_blob_references = 0;
    uint64_t reference_bytes_added = 0;
    uint64_t reference_bytes_removed = 0;
    uint64_t distinct_bytes_added = 0;
    uint64_t distinct_bytes_removed = 0;
    uint64_t retirements_matched = 0;
    bool doubt = false;
    bool overflow = false;

    void addShard(const RetiredMergeResult & merged) noexcept;
};

enum class SumsUnknownCause : uint8_t
{
    ParentSealWithoutSums,
    SizeDoubt,
    MatchedRetirement,
    SealOverCap,
    StepFailed,
    Arithmetic,
};

/// `parent_seal_without_sums`, `size_doubt`, `matched_retirement`, `seal_over_cap`, `step_failed`, `arithmetic`.
std::string_view sumsUnknownCauseName(SumsUnknownCause cause);

struct ComposedSums
{
    PoolPayloadSums sums;
    std::optional<SumsUnknownCause> blob_cause;       /// set when a blob figure is unknown
    std::optional<SumsUnknownCause> manifest_cause;   /// set when a manifest figure is unknown
};

/// New figures are the parent's plus the deltas. A `nullopt` delta is a failed step. A figure that cannot be
/// computed is unknown, never wrapped or clamped. Never throws.
ComposedSums composeSealSums(const PoolPayloadSums & parent, const std::optional<BlobSumsDelta> & blobs,
                             const std::optional<ManifestSumsDelta> & manifests) noexcept;

/// The parent of generation 0: an empty pool has all eight figures zero.
PoolPayloadSums zeroPoolPayloadSums();

bool isBlobSumsKnown(const PoolPayloadSums & sums);       /// all four blob figures set
bool isManifestSumsKnown(const PoolPayloadSums & sums);   /// all four manifest figures set

}
