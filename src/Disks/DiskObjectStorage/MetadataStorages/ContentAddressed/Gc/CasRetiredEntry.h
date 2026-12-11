#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasEtag.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasWriteResult.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobEnvelopeFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasBlobDigest.h>
#include <cstdint>
#include <optional>
#include <utility>

namespace DB::Cas
{

/// In-memory description of a blob incarnation condemned by the in-degree merge. The token and size
/// come from a `HEAD` of the blob, or from the intent's key when an adopted orphan's body is absent
/// or replaced; the exact-token deletion is issued later.
/// Entries are decoded from `RunMarker::Condemned` rows and are
/// returned through `RetiredMergeResult`; the type itself has no serialized representation.
struct RetiredEntry
{
    ObjectKind kind = ObjectKind::Blob;
    BlobRef ref{};
    PersistedEtag token;   /// the exact incarnation GC observed; the delete re-heads and compares it
    uint64_t size = 0;
    uint64_t condemn_round = 0;   /// the GC round that condemned this row. Consulted by GC only; the writer never reads it.
    bool delete_pending = false;  /// Set on a `pending` and a `standing` row, clear on a `candidate`.
    bool standing = false;           /// Implies `delete_pending`. The body of this incarnation is deleted or known absent; the intent still exists.
};

/// What a fold `HEAD` hook saw at a blob key: the body, nothing when it is absent, or `undecodable` for a body
/// shorter than the pool's blob envelope, which GC never condemns, adopts or deletes.
struct BlobHead
{
    std::optional<Meta> meta;
    bool undecodable = false;

    BlobHead(std::optional<Meta> meta_ = std::nullopt) : meta(std::move(meta_)) {} /// NOLINT(google-explicit-constructor)
    BlobHead(std::nullopt_t) {} /// NOLINT(google-explicit-constructor)
    BlobHead(Meta meta_) : meta(std::move(meta_)) {} /// NOLINT(google-explicit-constructor)

    static BlobHead undecodableBody()
    {
        BlobHead head;
        head.undecodable = true;
        return head;
    }
};

/// The fold's view of a blob `HEAD`: absent, undecodable when shorter than the envelope, else the payload size.
inline BlobHead classifyBlobBody(std::optional<Meta> observed, uint64_t blob_header_len)
{
    if (!observed)
        return std::nullopt;
    if (observed->size < blob_header_len)
        return BlobHead::undecodableBody();
    observed->size -= blob_header_len;
    return std::move(*observed);
}

}
