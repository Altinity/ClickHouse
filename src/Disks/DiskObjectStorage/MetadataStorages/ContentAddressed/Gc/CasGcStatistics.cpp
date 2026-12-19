#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcStatistics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRecordStreamFormat.h>

#include <base/defines.h>

#include <algorithm>
#include <limits>

namespace DB::Cas
{

namespace
{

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

        next.shards.push_back(line);
    }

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

uint64_t countStuckRemovals(std::span<const CatalogEntry> entries, const std::map<UInt128, RefLifeFoldState> & published_lives,
                            uint64_t round, uint64_t threshold_rounds)
{
    uint64_t stuck = 0;
    for (const CatalogEntry & entry : entries)
    {
        if (entry.state != NsState::Removing || !entry.removal_started_round)
            continue;
        if (const auto life = published_lives.find(entry.incarnation); life != published_lives.end() && life->second.cleanup_evidence)
            continue;
        const uint64_t started = *entry.removal_started_round;
        if (round >= started && round - started >= threshold_rounds)
            ++stuck;
    }
    return stuck;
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

namespace
{

/// The cause a group reports when several apply: the lowest rank wins.
uint8_t causeRank(SumsUnknownCause cause)
{
    switch (cause)
    {
        case SumsUnknownCause::StepFailed: return 0;
        case SumsUnknownCause::ParentSealWithoutSums: return 1;
        case SumsUnknownCause::SizeDoubt:
        case SumsUnknownCause::MatchedRetirement: return 2;
        case SumsUnknownCause::SealOverCap: return 3;
        case SumsUnknownCause::Arithmetic: return 4;
    }
    UNREACHABLE();
}

void raiseCause(std::optional<SumsUnknownCause> & group, SumsUnknownCause cause)
{
    if (!group || causeRank(cause) < causeRank(*group))
        group = cause;
}

/// `parent + added - removed`, or unknown on overflow or a result below zero. Wide arithmetic so that a sum
/// above the type's range that the subtraction brings back is not reported as overflow.
std::optional<uint64_t> applyDelta(uint64_t parent, uint64_t added, uint64_t removed)
{
    const unsigned __int128 total = static_cast<unsigned __int128>(parent) + added;
    if (total < removed)
        return std::nullopt;
    const unsigned __int128 result = total - removed;
    if (result > std::numeric_limits<uint64_t>::max())
        return std::nullopt;
    return static_cast<uint64_t>(result);
}

/// `hidden` is the cause that forces the figure unknown whatever the parent is, if any.
std::optional<uint64_t> composeFigure(
    const std::optional<uint64_t> & parent, uint64_t added, uint64_t removed, bool delta_overflow,
    std::optional<SumsUnknownCause> hidden, std::optional<SumsUnknownCause> & group_cause)
{
    if (!parent)
        raiseCause(group_cause, SumsUnknownCause::ParentSealWithoutSums);
    if (hidden)
        raiseCause(group_cause, *hidden);
    if (!parent || hidden)
        return std::nullopt;
    std::optional<uint64_t> result;
    if (!delta_overflow)
        result = applyDelta(*parent, added, removed);
    if (!result)
        raiseCause(group_cause, SumsUnknownCause::Arithmetic);
    return result;
}

/// An invariant between two figures: when both are set and `smaller` exceeds `larger`, neither can be trusted.
void enforceNotAbove(std::optional<uint64_t> & smaller, std::optional<uint64_t> & larger, std::optional<SumsUnknownCause> & group_cause)
{
    if (smaller && larger && *smaller > *larger)
    {
        smaller.reset();
        larger.reset();
        raiseCause(group_cause, SumsUnknownCause::Arithmetic);
    }
}

}

ManifestFigures manifestFiguresOf(const PartManifest & body, uint64_t stored_bytes) noexcept
{
    ManifestFigures figures;
    figures.manifests = 1;
    figures.stored_bytes = stored_bytes;
    for (const auto & entry : body.entries)
    {
        if (entry.placement != EntryPlacement::Inline)
            continue;
        ++figures.inline_files;
        /// Cannot wrap: every inline payload is held in `body`.
        figures.inline_bytes += entry.size();
    }
    return figures;
}

namespace
{

bool addFigures(ManifestFigures & total, const ManifestFigures & figures) noexcept
{
    bool overflow = false;
    overflow |= __builtin_add_overflow(total.manifests, figures.manifests, &total.manifests);
    overflow |= __builtin_add_overflow(total.stored_bytes, figures.stored_bytes, &total.stored_bytes);
    overflow |= __builtin_add_overflow(total.inline_files, figures.inline_files, &total.inline_files);
    overflow |= __builtin_add_overflow(total.inline_bytes, figures.inline_bytes, &total.inline_bytes);
    return overflow;
}

}

void ManifestSumsDelta::add(int sign, const ManifestFigures & figures) noexcept
{
    overflow |= addFigures(sign > 0 ? added : removed, figures);
}

void ManifestSumsDelta::merge(const ManifestSumsDelta & other) noexcept
{
    overflow |= other.overflow;
    overflow |= addFigures(added, other.added);
    overflow |= addFigures(removed, other.removed);
}

void BlobSumsDelta::addShard(const RetiredMergeResult & merged) noexcept
{
    overflow |= __builtin_add_overflow(blobs_referenced, merged.blobs_referenced, &blobs_referenced);
    overflow |= __builtin_add_overflow(prior_blobs_referenced, merged.prior_blobs_referenced, &prior_blobs_referenced);
    overflow |= __builtin_add_overflow(blob_references, merged.blob_references, &blob_references);
    overflow |= __builtin_add_overflow(prior_blob_references, merged.prior_blob_references, &prior_blob_references);
    overflow |= __builtin_add_overflow(reference_bytes_added, merged.reference_bytes_added, &reference_bytes_added);
    overflow |= __builtin_add_overflow(reference_bytes_removed, merged.reference_bytes_removed, &reference_bytes_removed);
    overflow |= __builtin_add_overflow(distinct_bytes_added, merged.distinct_bytes_added, &distinct_bytes_added);
    overflow |= __builtin_add_overflow(distinct_bytes_removed, merged.distinct_bytes_removed, &distinct_bytes_removed);
    overflow |= __builtin_add_overflow(retirements_matched, merged.retirements_matched, &retirements_matched);
    doubt |= merged.doubt;
}

std::string_view sumsUnknownCauseName(SumsUnknownCause cause)
{
    switch (cause)
    {
        case SumsUnknownCause::ParentSealWithoutSums: return "parent_seal_without_sums";
        case SumsUnknownCause::SizeDoubt: return "size_doubt";
        case SumsUnknownCause::MatchedRetirement: return "matched_retirement";
        case SumsUnknownCause::SealOverCap: return "seal_over_cap";
        case SumsUnknownCause::StepFailed: return "step_failed";
        case SumsUnknownCause::Arithmetic: return "arithmetic";
    }
    UNREACHABLE();
}

ComposedSums composeSealSums(const PoolPayloadSums & parent, const std::optional<BlobSumsDelta> & blobs,
                             const std::optional<ManifestSumsDelta> & manifests) noexcept
{
    ComposedSums composed;
    PoolPayloadSums & sums = composed.sums;

    const std::optional<SumsUnknownCause> blob_hidden = blobs ? std::nullopt : std::optional(SumsUnknownCause::StepFailed);
    const std::optional<SumsUnknownCause> byte_hidden = blobs && blobs->doubt ? std::optional(SumsUnknownCause::SizeDoubt) : blob_hidden;
    const BlobSumsDelta no_blobs;
    const BlobSumsDelta & b = blobs ? *blobs : no_blobs;
    const bool b_overflow = b.overflow;

    sums.blobs_referenced = composeFigure(parent.blobs_referenced, b.blobs_referenced, b.prior_blobs_referenced,
                                          b_overflow, blob_hidden, composed.blob_cause);
    sums.blob_references = composeFigure(parent.blob_references, b.blob_references, b.prior_blob_references,
                                         b_overflow, blob_hidden, composed.blob_cause);
    sums.blobs_referenced_payload_bytes = composeFigure(parent.blobs_referenced_payload_bytes, b.distinct_bytes_added,
                                                        b.distinct_bytes_removed, b_overflow, byte_hidden, composed.blob_cause);
    sums.blob_references_payload_bytes = composeFigure(parent.blob_references_payload_bytes, b.reference_bytes_added,
                                                       b.reference_bytes_removed, b_overflow, byte_hidden, composed.blob_cause);
    enforceNotAbove(sums.blobs_referenced, sums.blob_references, composed.blob_cause);
    enforceNotAbove(sums.blobs_referenced_payload_bytes, sums.blob_references_payload_bytes, composed.blob_cause);

    std::optional<SumsUnknownCause> manifest_hidden;
    if (!manifests || !blobs)
        manifest_hidden = SumsUnknownCause::StepFailed;
    else if (blobs->retirements_matched > 0)
        manifest_hidden = SumsUnknownCause::MatchedRetirement;
    const ManifestSumsDelta no_manifests;
    const ManifestSumsDelta & m = manifests ? *manifests : no_manifests;

    sums.manifests_owned = composeFigure(parent.manifests_owned, m.added.manifests, m.removed.manifests,
                                         m.overflow, manifest_hidden, composed.manifest_cause);
    sums.manifests_owned_stored_bytes = composeFigure(parent.manifests_owned_stored_bytes, m.added.stored_bytes,
                                                      m.removed.stored_bytes, m.overflow, manifest_hidden, composed.manifest_cause);
    sums.inline_files = composeFigure(parent.inline_files, m.added.inline_files, m.removed.inline_files,
                                      m.overflow, manifest_hidden, composed.manifest_cause);
    sums.inline_payload_bytes = composeFigure(parent.inline_payload_bytes, m.added.inline_bytes, m.removed.inline_bytes,
                                              m.overflow, manifest_hidden, composed.manifest_cause);
    return composed;
}

PoolPayloadSums zeroPoolPayloadSums()
{
    return PoolPayloadSums{0, 0, 0, 0, 0, 0, 0, 0};
}

bool isBlobSumsKnown(const PoolPayloadSums & sums)
{
    return sums.blobs_referenced && sums.blob_references && sums.blobs_referenced_payload_bytes && sums.blob_references_payload_bytes;
}

bool isManifestSumsKnown(const PoolPayloadSums & sums)
{
    return sums.manifests_owned && sums.manifests_owned_stored_bytes && sums.inline_files && sums.inline_payload_bytes;
}

}
