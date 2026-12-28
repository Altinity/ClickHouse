#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace DB::Cas
{

/// Shared vocabulary and policy registry for persisted content-addressed objects. The registry
/// supplies the version gate and the per-object text-file traits used by the codecs in this
/// directory; it does not own object bytes or storage lifecycle state.
///
/// Compatibility policy for every persisted format in this directory, starting with release 26.8:
///  - A pool written by 26.8 or a later release can be opened by every later release. Formats may
///    evolve, but only in increments that keep older objects readable.
///  - In rare, exceptional cases an upgrade may require an offline migration of the pool. Such a
///    release documents the migration and ships the tool for it.
///  - A release that starts to write a format an older release cannot read must also be able to keep
///    writing the older format, selected by a setting (a format version setting of the disk, or the
///    `compatibility` setting), so that a downgrade stays possible until the operator opts in.

/// The highest pool-format generation this build understands: an object is readable iff its
/// compatibility_version <= G_BUILD. Readers for every lower generation are kept.
constexpr uint32_t G_BUILD = 4;
/// The compatibility version stamped on ordinary objects: they carry no generation-2 construct, so
/// only a Move-bearing ref log is stamped `G_REF_MOVE`. What gates an older reader is the pool's
/// `min_reader_generation`.
constexpr uint32_t G_WRITE_FLOOR = 1;
/// The generation that introduced the committed-owner move in the ref log (`OwnerTransitionShape::Move`).
constexpr uint32_t G_REF_MOVE = 2;
/// The generation that introduced the forward-linked epoch tombstone (`RefLogTxn::next_epoch`), the sparse
/// `prev_epoch_seal` backlink and the two-field `_ckpt` body.
constexpr uint32_t G_REF_CHAIN = 3;
/// The generation of the blob deletion-intent protocol: a pool's `token_dialect`, `gc/state` header 4 with
/// `intent_sweep_cursor`, and the `standing` bit of condemned rows. This build opens only pools at this floor;
/// `clickhouse-disks cas-migrate-pool` raises an older pool to it.
constexpr uint32_t G_BLOB_INTENTS = 4;

/// Stable identifiers for every self-describing persisted object class. The text registry uses the
/// corresponding `type` string as the on-disk identity. Numeric values are part of the format history:
/// retired values remain unused so an old object can never be mistaken for a later class.
enum class FormatId : uint16_t
{
    Blob = 1,
    /// Values 2, 3, and 4 are retired. The former tree and GC-snapshot classes were replaced by the
    /// root-local part manifest, while the former mutable `cas_ref_shard` class was replaced by the
    /// immutable `RefSnapshot` and `RefLog` objects. Keep all three values unused.
    GcState = 5,
    /// Value 6 is retired: condemned state now rides source-edge runs and the fold-seal
    /// `condemned_summary`. Keep it unused. Value 7 is also retired: the build-watermark floor is
    /// carried by the `MountLease` beat rather than a standalone object.
    PoolMeta = 8,
    Roster = 9,
    /// Value 10 is retired: discovery authority is the pool-wide `cas/ref_catalog` object rather
    /// than a roots registry object or a physical stream listing.
    GcOutcomes = 11,
    PartManifest = 12,    /// Immutable root-local `cas_part_manifest` payload-hybrid text object.
    RunFile = 13,         /// Deterministic, uncompressed `cas_run` GC source-edge NDJSON stream.
    FoldSeal = 14,        /// Write-once `cas_fold_seal` coverage and blob-target/cleanup-run object.
    /// Value 15 is retired: the fold seal is the sole per-generation coverage record after the
    /// one-pass GC round. The following three classes are per-server-root mount-safety objects.
    Owner = 16,           /// `cas_owner` anchor from server-root ID to server UUID.
    ServerEpoch = 17,     /// `cas_epoch` writer-epoch fence carrying `next_writer_epoch` and an optional `allocation_nonce`.
    MountLease = 18,      /// Live `cas_mount_lease` object.
    /// These identifiers cover objects that were added to the registry after their initial codecs:
    /// the ref transaction log, complete ref snapshot, legacy blob marker, and GC heartbeat.
    /// Their values are frozen and must never be reused.
    RefLog = 19,          /// cas_ref_log     — ref transaction log object
    RefSnapshot = 20,     /// cas_ref_snap    — complete per-namespace ref table
    BlobMeta = 21,        /// cas_blob_meta   — legacy per-blob marker
    GcHeartbeat = 22,     /// cas_gc_hb       — GC leader heartbeat
    RefCkpt = 23,         /// cas_ref_ckpt    — per-namespace checkpoint (INV-4)
    RefCatalog = 24,      /// cas_ref_catalog — the whole-pool namespace catalog (INV-3)
    GcMaintenanceState = 25, /// cas_gc_maintenance_state — leak-only namespace-janitor cursor
    BlobIntent = 26,      /// cas_blob_intent — constant record of a blob deletion intent
    FoldStats = 27,       /// cas_fold_stats — advisory pool statistics of one GC fold
};

/// Returns the writer generation stamped on newly written objects. The current pre-roster writer
/// always stamps `G_BUILD`.
uint32_t currentWriterVersion();

/// Returns the compatibility generation stamped on newly written objects: always `G_WRITE_FLOOR`.
/// Readers reject values above `G_BUILD`.
uint32_t currentCompatibilityVersion();

/// Unit tests only: lets a generation-2 build act as an older reader by lowering the read ceiling.
/// `std::nullopt` restores `G_BUILD`.
void setReadCeilingForTest(std::optional<uint32_t> ceiling);

/// The highest generation this process reads: `G_BUILD`, or the test override.
uint32_t currentReadCeiling();

/// Applies the common fail-closed reader gate. If an object's `compatibility_version` exceeds
/// `currentReadCeiling()`, throws `UNKNOWN_FORMAT_VERSION` before the caller interprets the body; `what`
/// identifies the object in the exception message. The pool's `min_reader_generation` goes through the
/// same ceiling (`decodePoolMeta`).
void checkCompatibility(uint32_t compatibility_version, std::string_view what);

/// One append-only entry in a class's format history. At `generation`, the class's ENCODING or the
/// MEANING of what it encodes changed, and a reader must understand at least `min_reader` to read an
/// object written at that generation. Additive changes retain the previous reader floor; breaking
/// changes set the floor to the change generation itself — even when not one byte of the encoding
/// moves: a change that makes ids dense, for example, leaves the bytes readable but their MEANING
/// unreadable to an older build, so the floor is the change generation.
struct FormatChangePoint
{
    uint16_t generation;
    uint16_t min_reader;
};

/// Returns the append-only change-point history for `id`, oldest first. After the pre-release
/// generation reset every class carries the shared `{1, 1}` baseline. A class born LATER than the
/// current baseline must begin its history at its birth generation, not at 1 — claiming an earlier
/// entry would say an older reader could read an object kind that did not yet exist. Future changes
/// append entries without editing old ones.
std::span<const FormatChangePoint> changePoints(FormatId id);

/// The text-format registry has one row per decodable persisted object. Each row is the single source
/// for the header-line `type`, body family, unknown-key policy, compression policy, and fail-closed
/// size caps. A format missing from this registry cannot be decoded.

/// The shape of a text object body: a materialized control object, a streamed sorted record sequence,
/// or a descriptor followed by raw payload bytes.
enum class TextFamily : uint8_t { Control = 1, RecordStream = 2, PayloadHybrid = 3 };

/// Deterministic storage policy. `Always` uses whole-object zstd and a `.zst` key suffix; `Never`
/// remains raw; `PinnedRaw` is raw because byte adoption compares the serialized bytes.
enum class CompressionPolicy : uint8_t { Never = 1, Always = 2, PinnedRaw = 3 };

/// Codec metadata for one registered text object. The byte caps apply to decompressed object content
/// and individual text lines; `object_cap == 0` means a streamed format has no whole-object cap.
struct FormatTraits
{
    FormatId id;
    std::string_view type;      /// header-line "type" value
    TextFamily family;
    CompressionPolicy compression;
    uint64_t object_cap;        /// max DECOMPRESSED object bytes; 0 = uncapped (streamed)
    uint64_t line_cap;          /// max bytes of one text line
};

/// Returns the traits for `id`. Throws `LOGICAL_ERROR` for `FormatId::Roster`, which is reserved and
/// has no codec or traits row yet.
const FormatTraits & traitsFor(FormatId id);
/// Looks up a header-line `type` string. Returns nullptr for an unregistered type; it does not throw
/// because callers use this result to classify the input before decoding it.
const FormatTraits * traitsForType(std::string_view type);
std::span<const FormatId> allRegisteredFormatIds();

/// The largest number of STORED bytes any materialized object may occupy: the largest whole-object
/// cap in the registry, expanded by zstd's worst-case bound because the `Always` policy stores those
/// objects compressed. A materialized read refuses anything larger rather than allocating it. A
/// format with no whole-object cap is streamed rather than materialized, so it does not raise this
/// bound.
uint64_t casMaxStoredObjectBytes();
/// Returns the storage-key suffix for `id`: `.zst` for `Always`, and an empty suffix otherwise.
/// Key builders use this policy directly so a point lookup never has to inspect the object body or
/// try multiple keys.
std::string_view storedSuffix(FormatId id);

}
