#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcStatistics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRecordStreamFormat.h>

#include <algorithm>

namespace DB::Cas
{

namespace
{

/// Adds `value` to `total`; `total` becomes unset on overflow or when it already was.
void addToTotal(std::optional<uint64_t> & total, uint64_t value)
{
    uint64_t sum = 0;
    if (!total || __builtin_add_overflow(*total, value, &sum))
        total.reset();
    else
        total = sum;
}

const FoldStatsShard * findShard(const FoldStats & stats, uint64_t shard)
{
    const auto it = std::lower_bound(stats.shards.begin(), stats.shards.end(), shard,
        [](const FoldStatsShard & line, uint64_t wanted) { return line.shard < wanted; });
    return it != stats.shards.end() && it->shard == shard ? &*it : nullptr;
}

}

bool isBoundTo(const FoldStatsHead & head, uint64_t generation, uint64_t attempt, const UInt128 & seal_checksum)
{
    return head.generation == generation && head.attempt == attempt && head.seal_checksum == seal_checksum;
}

FoldStats continueFrom(const FoldStats * parent, FoldStatsHead head, std::span<const FoldStatsShardInput> shards)
{
    if (parent && !parent->is_complete)
        parent = nullptr;

    FoldStats next;
    next.shards.reserve(shards.size());
    std::optional<uint64_t> blobs_total = 0;
    std::optional<uint64_t> references_total = 0;

    for (size_t shard = 0; shard < shards.size(); ++shard)
    {
        const FoldStatsShardInput & input = shards[shard];
        FoldStatsShard line;
        line.shard = shard;
        switch (input.source)
        {
            case FoldStatsShardInput::Source::Reduced:
                line.blobs_referenced = input.blobs_referenced;
                line.blob_references = input.blob_references;
                break;
            case FoldStatsShardInput::Source::NoRun:
                line.blobs_referenced = 0;
                line.blob_references = 0;
                break;
            case FoldStatsShardInput::Source::Carried:
                if (const FoldStatsShard * kept = parent ? findShard(*parent, shard) : nullptr)
                {
                    line.blobs_referenced = kept->blobs_referenced;
                    line.blob_references = kept->blob_references;
                }
                break;
        }
        /// A line with one count only is unknown as a whole: a total over it would be a lower bound.
        if (!line.blobs_referenced || !line.blob_references)
            line.blobs_referenced = line.blob_references = std::nullopt;

        if (line.blobs_referenced)
        {
            addToTotal(blobs_total, *line.blobs_referenced);
            addToTotal(references_total, *line.blob_references);
        }
        else
        {
            blobs_total.reset();
            references_total.reset();
        }
        next.shards.push_back(line);
    }

    head.blobs_referenced = blobs_total;
    head.blob_references = references_total;
    next.head = std::move(head);
    next.is_complete = true;
    return next;
}

void countCatalogStates(std::span<const CatalogEntry> entries, FoldStatsHead & head)
{
    uint64_t live = 0;
    uint64_t creating = 0;
    uint64_t removing = 0;
    std::optional<uint64_t> oldest_removing;
    bool is_oldest_unknown = false;
    for (const CatalogEntry & entry : entries)
    {
        switch (entry.state)
        {
            case NsState::Live: ++live; break;
            case NsState::Creating: ++creating; break;
            case NsState::Removing:
            {
                ++removing;
                const uint64_t started = entry.removal_started_round.value_or(0);
                if (started == 0)
                    is_oldest_unknown = true;
                else
                    oldest_removing = std::min(oldest_removing.value_or(started), started);
                break;
            }
        }
    }
    head.namespaces_live = live;
    head.namespaces_creating = creating;
    head.namespaces_removing = removing;
    head.oldest_removing_round = is_oldest_unknown ? std::nullopt : oldest_removing;
}

UInt128 foldSealChecksum(std::string_view stored_bytes)
{
    return sourceEdgeRunChecksum(stored_bytes);
}

FoldStats headOnlySnapshot(FoldStatsHead head)
{
    FoldStats snapshot;
    snapshot.head = std::move(head);
    snapshot.is_complete = false;
    return snapshot;
}

ManifestFigures manifestFiguresOf(const PartManifest &, uint64_t) noexcept { return {}; }
void ManifestSumsDelta::add(int, const ManifestFigures &) noexcept {}
void ManifestSumsDelta::merge(const ManifestSumsDelta &) noexcept {}
void BlobSumsDelta::addShard(const RetiredMergeResult &) noexcept {}
std::string_view sumsUnknownCauseName(SumsUnknownCause) { return {}; }
ComposedSums composeSealSums(const PoolPayloadSums &, const std::optional<BlobSumsDelta> &, const std::optional<ManifestSumsDelta> &) noexcept { return {}; }
PoolPayloadSums zeroPoolPayloadSums() { return {}; }
bool isBlobSumsKnown(const PoolPayloadSums &) { return false; }
bool isManifestSumsKnown(const PoolPayloadSums &) { return false; }

}
