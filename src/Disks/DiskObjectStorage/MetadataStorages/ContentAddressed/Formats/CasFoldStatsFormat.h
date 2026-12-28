#pragma once
#include <base/extended_types.h>
#include <base/types.h>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace DB::Cas
{

/// The pool statistics of one GC fold, an immutable object next to the fold seal at
/// `gc/gen/<generation>/attempt/<attempt>/fold_stats.zst`. It is advisory: no GC decision reads it, and
/// builds that do not know it never read its key.
///
/// Layout: header line, head line, one line per GC shard, `{"head_end":<shards>}`, then a section of
/// life lines (none are written today) closed by `{"n":<lives>}`. A reader skips unknown keys on every
/// line and skips life lines it does not know, so later fields and a later life section need no new
/// format version.
///
/// Every count is optional: an absent key means "unknown", never zero.
struct FoldStatsHead
{
    /// Identity: the object describes the seal `(generation, attempt)` whose bytes hash to `seal_checksum`.
    uint64_t generation = 0;
    uint64_t attempt = 0;
    UInt128 seal_checksum{};

    uint64_t round = 0;
    uint64_t written_at_ms = 0;
    UInt128 gc_id{};
    String server_root_id;

    std::optional<uint64_t> namespaces_live;
    std::optional<uint64_t> namespaces_creating;
    std::optional<uint64_t> namespaces_removing;
    std::optional<uint64_t> namespaces_stuck_removing;
    /// Smallest `removal_started_round` over the `Removing` namespaces. Unset when none is `Removing`, or when a
    /// `Removing` row carries round 0, which names no round.
    std::optional<uint64_t> oldest_removing_round;
    std::optional<uint64_t> namespaces_held;
    std::optional<uint64_t> server_roots_live;
    std::optional<uint64_t> server_roots_fenced;
    std::optional<uint64_t> ref_log_objects;
    std::optional<uint64_t> blobs_condemned;
    std::optional<uint64_t> blobs_condemned_stored_bytes;
    /// Unset also when no condemned row is waiting for its delete.
    std::optional<uint64_t> oldest_candidate_condemn_round;
    /// The pool sums of the fold seal this object describes; each is unset while the seal does not know it.
    std::optional<uint64_t> blobs_referenced;
    std::optional<uint64_t> blob_references;
    std::optional<uint64_t> blobs_referenced_payload_bytes;
    std::optional<uint64_t> blob_references_payload_bytes;
    std::optional<uint64_t> manifests_owned;
    std::optional<uint64_t> manifests_owned_stored_bytes;
    std::optional<uint64_t> inline_files;
    std::optional<uint64_t> inline_payload_bytes;

    bool operator==(const FoldStatsHead &) const = default;
};

/// Counts of one GC shard's surviving references. Both are unset when the shard is unknown.
struct FoldStatsShard
{
    uint64_t shard = 0;
    std::optional<uint64_t> blobs_referenced;
    std::optional<uint64_t> blob_references;

    bool operator==(const FoldStatsShard &) const = default;
};

struct FoldStats
{
    FoldStatsHead head;
    /// Strictly ascending by `shard`.
    std::vector<FoldStatsShard> shards;
    /// Memory only, never persisted. False for a snapshot that holds the head and no shard lines: it
    /// cannot be continued, and `encodeFoldStats` refuses it.
    bool is_complete = false;

    bool operator==(const FoldStats &) const = default;
};

struct FoldStatsCaps
{
    uint64_t line_cap;     /// longest decodable line, excluding the '\n' terminator
    uint64_t object_cap;   /// largest whole object
};
FoldStatsCaps foldStatsCaps();

/// `LIMIT_EXCEEDED` when `encoded_bytes` is over the object cap. Equality fits.
void checkFoldStatsObjectBytes(uint64_t encoded_bytes);

/// Encodes the uncompressed text; the caller applies `sealObject`. Throws before returning any bytes:
/// `LIMIT_EXCEEDED` over a line or object cap, `BAD_ARGUMENTS` for an incomplete snapshot or shards
/// that are not strictly ascending.
String encodeFoldStats(const FoldStats & stats);

/// Calls `f(wire_key, value)` for every optional count of the head, set or not, in wire order. For
/// readers that print the head (`cas-inspect`) without keeping a second list of the counts.
void forEachFoldStatsCount(
    const FoldStatsHead & head, const std::function<void(std::string_view, const std::optional<uint64_t> &)> & f);

/// Decodes the whole object. `CORRUPTED_DATA` on any malformed body, a missing identity field, a
/// `head_end` that does not match the shard lines, or a trailer that does not match the life lines.
FoldStats decodeFoldStats(std::string_view data);

/// Decodes the header and head line only; the rest of the body is not read or validated.
FoldStatsHead decodeFoldStatsHead(std::string_view data);

}
