#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedSettings.h>

#include <Core/BaseSettings.h>
#include <Core/BaseSettingsFwdMacrosImpl.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasServerRoot.h>
#include <Common/Exception.h>
#include <Common/logger_useful.h>
#include <Poco/Util/AbstractConfiguration.h>
#include <algorithm>
#include <filesystem>
#include <string_view>
#include <vector>

#include <fmt/ranges.h>

namespace fs = std::filesystem;

namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int NO_ELEMENTS_IN_CONFIG;
    extern const int UNKNOWN_SETTING;
}

namespace
{
/// Observers wait for the lease a holder declares, so a long lease would block reclaim of a silently
/// dead member for that long. The configured TTL is clamped here, before anything derives from it.
constexpr UInt64 max_mount_lease_ttl_ms = 600'000;

/// Poco renders repeated XML elements as `name`, `name[1]`, `name[2]` -- the convention
/// `StorageURL` and `HTTPDictionarySource` both handle when reading repeated `<header>` elements.
/// A key of ours that appears twice must be recognised by its base name rather than passed over as
/// foreign, or the first value would silently win where a duplicate used to be an error.
struct ConfigKeyName
{
    std::string_view base;
    bool repeated = false;
};

ConfigKeyName splitRepeatIndex(const std::string & key)
{
    const auto bracket = key.find('[');
    if (bracket == std::string::npos)
        return {key, false};
    return {std::string_view(key).substr(0, bracket), true};
}

constexpr std::string_view CAS_KEY_PREFIX = "cas_";
}

/// The disk configuration element is shared by the object-storage and generic disk layers, as
/// well as CAS. Only the user-facing CAS keys carry the `cas_` prefix; every other key belongs to
/// one of the other consumers. The declarations keep their unprefixed internal setting names.
#define LIST_OF_CONTENT_ADDRESSED_SETTINGS(DECLARE, ALIAS) \
    DECLARE(String, scratch_path, "", "Server-local scratch dir for the write-buffer spill; a relative value is anchored to the server data path", 0) \
    DECLARE(Bool,   gc_enabled, true, "Run the background GC scheduler on this disk", 0) \
    DECLARE(UInt64, gc_interval_sec, 60, "Seconds between background GC rounds (>= 1)", 0) \
    DECLARE(String, blob_hash, "cityhash128", "Pool blob content-hash function (cityhash128 | xxh3-128 | sha256); fixed at pool creation", 0) \
    DECLARE(Bool,   blob_hash_allow_new, false, "Explicit opt-in to admit a NEW hash algo into an existing pool's algos_used", 0) \
    DECLARE(UInt64, gc_snapshot_generations_to_keep, 3, "GC snapshot generations retained. at least 1. 1 is loaded as 2: with one a round that loses its commit can delete the generation the pool still adopts. 0 is refused", 0) \
    DECLARE(UInt64, gc_shards, 1, "Blob-hash-prefix reducer shards (>= 1); creation-time only", 0) \
    DECLARE(UInt64, manifest_sweep_list_budget_keys, 1000, "Maximum number of manifest keys to list per orphan-manifest sweep page (0 pauses the sweep and preserves its cursor)", 0) \
    DECLARE(UInt64, orphan_manifest_sweep_interval_sec, 3600, "Seconds to wait after a completed orphan-manifest sweep before starting the next one (0 = no wait)", 0) \
    DECLARE(UInt64, intent_sweep_list_budget_keys, 999, "Keys of blob-intents/ one GC round lists to find deletion intents with no row, 1 to 999: one LIST response", 0) \
    DECLARE(UInt64, manifest_sweep_delete_budget_keys, 100, "Orphan-manifest sweep candidate budget per round: keys that pass every retain check, whose bodies are read and decided", 0) \
    DECLARE(UInt64, gc_round_graduation_budget, 0, "Retired; when gc_round_intent_create_budget is not set, its value applies to that setting", SettingsTierType::OBSOLETE) \
    DECLARE(UInt64, gc_round_intent_create_budget, 0, "Maximum deletion-intent creates per GC round, summed over every GC shard; a blob over the cap stays a candidate and is created in a later round (0 = unbounded)", 0) \
    DECLARE(UInt64, gc_round_redelete_budget, 0, "Maximum pending rows one GC round settles, summed over every GC shard: an untouched pending row whose body it reads to decide its delete, and a touched pending row that moves to standing; a row over the cap waits for a later round (0 = unbounded)", 0) \
    DECLARE(UInt64, gc_round_sweep_namespace_budget, 20, "Orphan-manifest sweep: distinct namespaces per page whose protection view may be built (0 = unbounded)", 0) \
    DECLARE(UInt64, gc_round_sweep_recovery_op_budget, 5000, "Orphan-manifest sweep: committed-tail ref-log GET/decode ops the recovery walk may spend per round (0 = unbounded)", 0) \
    DECLARE(UInt64, gc_round_ref_cleanup_budget, 0, "Ref-object cleanup (covered log/snapshot deletes) cap per round (0 = unbounded)", 0) \
    DECLARE(UInt64, gc_round_prefix_wholesale_budget, 20000, "Generation-prefix wholesale delete (prune only) object cap per round (0 = unbounded)", 0) \
    DECLARE(UInt64, gc_round_handoff_prefix_wholesale_budget, 0, "Post-CAS hand-off generation-prefix reclaim object cap per round, reserved separately from gc_round_prefix_wholesale_budget so a prune-heavy round cannot starve the one-shot hand-off (0 = unbounded)", 0) \
    DECLARE(UInt64, gc_round_outcome_entry_budget, 0, "GcOutcomes per-round entry cap across the redelete/spared audit log (0 = unbounded)", 0) \
    DECLARE(UInt64, mount_lease_ttl_ms, 40000, "Mount lease validity after a successful claim or renewal, in milliseconds", 0) \
    DECLARE(UInt64, mount_renew_period_ms, Cas::kDefaultMountRenewPeriodMs, "Interval between background mount lease renewals, in milliseconds", 0) \
    DECLARE(Bool, unsafe_remount_no_delay, false, "Reclaim a mount slot that carries this server's own uuid at once after a hard restart, without observing the slot's token for the lease TTL. Unsafe whenever two processes can hold the same server_uuid (a copied uuid file, a stalled predecessor): after such a reclaim the predecessor can still start conditional writes until its own cutoff (confirmed deadline − margin − 2 × envelope) or until its next renewal meets the token guard, and a request it already sent may materialize later. Within each namespace life's ref-log stream, an append conditionally creates the slot identified by (writer_epoch, sequence). Recovery uses a tombstone to close an older epoch that may have ended uncleanly. An overlapping predecessor can still overwrite a file in the same namespace life with bytes it already holds, or move a catalog entry it observed from Live to Removing while that exact entry still matches. This can lose a metadata update or leave the namespace stuck in Removing. Enable this setting only when external controls guarantee that at most one live process can use the same cas_server_root_id and server_uuid for the pool.", 0) \
    DECLARE(String, server_root_id, "", "REQUIRED explicit layout subtree identity; macros expand as in the s3 endpoint", 0) \
    DECLARE(UInt64, part_folder_cache_bytes, 64ULL << 20, "Part-folder view cache byte budget (0 disables retention)", 0) \
    DECLARE(UInt64, part_folder_cache_max_entries, 10000, "Part-folder view cache entry cap", 0) \
    DECLARE(UInt64, part_folder_cache_max_entry_bytes, 16ULL << 20, "Oversized part-folder views bypass retention above this size", 0) \
    DECLARE(Bool,   allow_packed_parts, false, "Allow new MergeTree parts on this disk to use the Packed format", 0) \
    DECLARE(UInt64, manifest_decode_cache_bytes, 128ULL << 20, "Manifest DECODE cache byte budget (0 disables)", 0) \
    DECLARE(UInt64, gc_meta_pool_size, 16, "Ignored: GC writes no per-blob metadata objects", SettingsTierType::OBSOLETE) \
    DECLARE(UInt64, gc_io_concurrency, 48, "Maximum number of threads in the GC I/O pool. Used for fold and rebuild read-ahead, deletion-intent creates, orphan-manifest sweep planning reads, the HEAD plus conditional DELETE of scheduled blob deletes, and namespace janitor batch deletes. Other GC requests run on the round thread. 1 disables parallel GC I/O", 0) \
    DECLARE(UInt64, gc_bulk_delete_chunk_keys, 1000, "Maximum keys per GC delete request for conditional blob-body deletes and ordinary deletes of write-once objects, including deletion intents. Range 1 to 1000, capped by the storage limit for the respective operation. 1 makes every blob-body delete request one key. Blob-body delete requests start at cas_gc_blob_delete_initial_chunk_keys", 0) \
    DECLARE(UInt64, gc_blob_delete_initial_chunk_keys, 8, "Keys per conditional blob-body delete request that GC starts from. Range 1 to 1000; above cas_gc_bulk_delete_chunk_keys, the storage limit or max(1, cas_gc_blob_delete_max_keys_in_flight / workers) of a wave, that bound is used. On a wave that starts with at least 8 workers and enough keys, two workers at a time try 4 times the size and two try single deletes, and the size moves to a tried size that takes at most 80% of the time per key of the others; whether a wave runs trials is decided at its start, and each trial round also needs enough keys left. A request slower than half of cas_attempt_timeout_ms, partly answered with retryable errors, or failed with a retryable error, a one-key request after its retries included, lowers the size and holds a ceiling for 256 answered requests, 4 times longer after each further one, up to 4096. When the hold ends in a wave without trials, one request of this size, within the wave's bound, goes out, and every worker uses its size once it is answered in time; after one refused for good, the next waits as long as a hold. Set 1 for a store where batches cost more per key than single deletes and GC waves are small", 0) \
    DECLARE(UInt64, gc_blob_delete_max_keys_in_flight, 3072, "Total keys one GC keeps in concurrent conditional blob-delete requests. A wave divides it by its workers, at least 1 key per request. The default fits AWS S3; raise it for a store that takes more, lower it when the store answers SlowDown", 0) \
    DECLARE(UInt64, attempt_timeout_ms, 5000, "Budget for one HTTP attempt of a writable Native mount's control-plane requests (read, head, list, remove, conditional write), at least 1. With the connect cap it forms the attempt envelope the lease arithmetic reserves", 0) \
    DECLARE(UInt64, request_window_ms, Cas::kDefaultRequestWindowMs, "How long one failing request keeps starting attempts before it gives up with a retryable error, in milliseconds, measured from the start of that request. The same value bounds, on its own, the wait in the catalog queue and the time after which a copy-source confirm starts no new poll pass. The read that settles an unclear write has its own window. Loops are capped by count: a conditional update is decided at most 100 times, a catalog update submitted at most 100 times, a blob publication tried at most 8 times, and recovery of a table walks at most 8 times. Must exceed twice the attempt envelope for a writable disk and the envelope for a read-only one, or the disk refuses to open", 0) \
    DECLARE(UInt64, lease_safety_margin_ms, 2000, "Startup-only margin validated against the mount lease TTL: attempt envelope + this must be strictly less than the TTL, and renew period + 2 × envelope + this too", 0) \
    DECLARE(String, staging_backend, "local", "Blob staging backend (local | s3); s3 is opt-in", 0) \

DECLARE_SETTINGS_TRAITS(ContentAddressedSettingsTraits, LIST_OF_CONTENT_ADDRESSED_SETTINGS, CONTENT_ADDRESSED_SETTINGS_SUPPORTED_TYPES)

struct ContentAddressedSettingsImpl : public BaseSettings<ContentAddressedSettingsTraits>
{
    /// Parsed by `validate` from the corresponding string setting; cached here (rather than
    /// re-parsed on every access) because the public header only forward-declares
    /// `Cas::StagingBackend` and cannot store it by value.
    Cas::BlobHashAlgo blob_hash_algo_cached = Cas::BlobHashAlgo::CityHash128;
    bool skip_access_check_cached = false;
    Cas::StagingBackend staging_backend_cached = Cas::StagingBackend::Local;
};

IMPLEMENT_SETTINGS_TRAITS_CUSTOM_IMPL(ContentAddressedSettingsTraits, LIST_OF_CONTENT_ADDRESSED_SETTINGS, ContentAddressedSettings, ContentAddressedSetting)

ContentAddressedSettings::ContentAddressedSettings() : impl(std::make_unique<ContentAddressedSettingsImpl>())
{
}

ContentAddressedSettings::~ContentAddressedSettings() = default;

CONTENT_ADDRESSED_SETTINGS_SUPPORTED_TYPES(ContentAddressedSettings, IMPLEMENT_SETTING_SUBSCRIPT_OPERATOR)

ContentAddressedSettings::ContentAddressedSettings(const ContentAddressedSettings & settings)
    : impl(std::make_unique<ContentAddressedSettingsImpl>(*settings.impl))
{
}

void ContentAddressedSettings::loadFromConfig(
    const Poco::Util::AbstractConfiguration & config,
    const std::string & config_prefix,
    const std::string & scratch_path_anchor_if_relative,
    const std::string & default_scratch_path,
    const MacroExpander & expand_macros)
{
    Poco::Util::AbstractConfiguration::Keys config_keys;
    config.keys(config_prefix, config_keys);

    ContentAddressedSettings candidate(*this);
    std::vector<std::string> prefixed_names;
    std::vector<std::string> legacy_names;

    for (const std::string & key : config_keys)
    {
        const auto [base, repeated] = splitRepeatIndex(key);

        if (base.starts_with(CAS_KEY_PREFIX))
        {
            if (repeated)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "content_addressed disk `{}`: `{}` is set more than once", config_prefix, base);
            prefixed_names.emplace_back(base.substr(CAS_KEY_PREFIX.size()));
        }
        else if (ContentAddressedSettingsImpl::hasBuiltin(base))
        {
            if (repeated)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "content_addressed disk `{}`: `{}` is set more than once", config_prefix, base);
            legacy_names.emplace_back(base);
        }
        /// Anything else belongs to another consumer of this disk block -- the object storage, the
        /// generic disk layer, the proxy resolver -- and is neither read nor judged here.
    }

    for (const std::string & key : legacy_names)
    {
        if (std::find(prefixed_names.begin(), prefixed_names.end(), key) != prefixed_names.end())
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "content_addressed disk `{}`: both `{}` and `cas_{}` are set; remove the unprefixed "
                "one", config_prefix, key, key);
    }

    for (const std::string & key : config_keys)
    {
        const auto base = splitRepeatIndex(key).base;
        if (base.starts_with(CAS_KEY_PREFIX))
        {
            const auto internal_name = base.substr(CAS_KEY_PREFIX.size());
            if (!ContentAddressedSettingsImpl::hasBuiltin(internal_name))
                BaseSettingsHelpers::throwSettingNotFound(base);
            candidate.impl->set(internal_name, config.getString(config_prefix + "." + key));
        }
    }

    for (const std::string & key : legacy_names)
    {
        candidate.impl->set(key, config.getString(config_prefix + "." + key));
    }

    /// Not a CAS setting: the generic disk layer reads this same unprefixed key for its own access
    /// check, so one spelling must serve both.
    candidate.impl->skip_access_check_cached = config.getBool(config_prefix + ".skip_access_check", false);

    auto & settings = candidate;

    /// Server-local scratch dir for the write-buffer spill. Mirrors how other metadata storages
    /// compute their local working dir: a real filesystem path, NEVER the object-storage key
    /// prefix. A configured RELATIVE scratch path is anchored to `scratch_path_anchor_if_relative`
    /// (the caller-provided server data path), NOT the process CWD (which varies by launch method)
    /// and NOT `default_scratch_path` -- that default is itself a per-disk subdirectory of the
    /// server data path (`.../disks/<name>/cas_scratch/`), so anchoring a relative override to it
    /// instead of to the server data path directly would silently nest the override two levels
    /// deeper than intended (review finding: this is exactly the pre-existing factory's anchor,
    /// which callers already depend on in shipped configs). The default is already absolute; only
    /// an explicit relative override needs anchoring, and only to the server-data-path anchor.
    if (settings[ContentAddressedSetting::scratch_path].changed)
    {
        if (fs::path(settings[ContentAddressedSetting::scratch_path].value).is_relative())
            settings[ContentAddressedSetting::scratch_path] = (fs::path(scratch_path_anchor_if_relative) / settings[ContentAddressedSetting::scratch_path].value).string();
    }
    else
    {
        settings[ContentAddressedSetting::scratch_path] = default_scratch_path;
    }

    /// Phase 0 (mount safety): macros expand here exactly as in the s3 `endpoint`
    /// (`ObjectStorageFactory`): on a multi-replica stand every replica mounts ONE shared pool
    /// (same endpoint) and must own a DISTINCT subtree, so the natural single-template config is
    /// `<cas_server_root_id>{replica}</cas_server_root_id>`. An unknown macro throws (fail closed, via the
    /// caller-supplied `expand_macros`). Gated on `.changed`: assigning unconditionally would mark the
    /// field changed even when the key was ABSENT from config, defeating `validate`'s `.changed` check
    /// below (the ABSENT-vs-invalid `NO_ELEMENTS_IN_CONFIG`-vs-`BAD_ARGUMENTS` distinction) -- a missing
    /// key must reach `validate` still unchanged, not silently expanded-in-place to the same empty string.
    if (settings[ContentAddressedSetting::server_root_id].changed)
        settings[ContentAddressedSetting::server_root_id] = expand_macros(settings[ContentAddressedSetting::server_root_id].value);

    candidate.validate();

    /// The unprefixed spelling is accepted for a bounded period, because configurations using it
    /// already exist outside this repository. Deleting this block is what closes that period: an
    /// unprefixed CAS setting name then throws instead, naming the spelling to use.
    if (!legacy_names.empty())
        LOG_WARNING(getLogger("ContentAddressedSettings"),
            "content_addressed disk `{}`: {} use the superseded unprefixed spelling and are applied "
            "for now; write them with the `cas_` prefix. Support for the unprefixed spelling will be "
            "removed.", config_prefix, fmt::join(legacy_names, ", "));

    /// Retired settings, declared so that an existing configuration still loads.
    if (candidate[ContentAddressedSetting::gc_meta_pool_size].changed)
        LOG_WARNING(getLogger("ContentAddressedSettings"),
            "content_addressed disk `{}`: `cas_gc_meta_pool_size` is ignored: GC writes no per-blob metadata objects",
            config_prefix);
    /// The retired cap carries over, so an upgrade does not lift an operator's bound on a round's intent creates.
    const UInt64 retired_create_budget = candidate[ContentAddressedSetting::gc_round_graduation_budget].value;
    if (candidate[ContentAddressedSetting::gc_round_graduation_budget].changed)
    {
        if (candidate[ContentAddressedSetting::gc_round_intent_create_budget].changed)
            LOG_WARNING(getLogger("ContentAddressedSettings"),
                "content_addressed disk `{}`: `cas_gc_round_graduation_budget` is retired and ignored, because "
                "`cas_gc_round_intent_create_budget` is set; remove the retired setting", config_prefix);
        else
        {
            candidate[ContentAddressedSetting::gc_round_intent_create_budget] = retired_create_budget;
            LOG_WARNING(getLogger("ContentAddressedSettings"),
                "content_addressed disk `{}`: `cas_gc_round_graduation_budget` is retired; its value {} applies to "
                "`cas_gc_round_intent_create_budget`; write that setting instead", config_prefix, retired_create_budget);
        }
    }

    /// 1 is raised so an existing configuration still loads.
    if (candidate[ContentAddressedSetting::gc_snapshot_generations_to_keep].value == 1)
    {
        candidate[ContentAddressedSetting::gc_snapshot_generations_to_keep] = 2;
        LOG_WARNING(getLogger("ContentAddressedSettings"),
            "content_addressed disk `{}`: `cas_gc_snapshot_generations_to_keep` = 1 is loaded as 2, because with one "
            "generation GC can remove the generation it has just adopted", config_prefix);
    }

    impl.swap(candidate.impl);
}

void ContentAddressedSettings::validate()
{
    auto & settings = *this;

    if (settings[ContentAddressedSetting::gc_interval_sec] == 0 || settings[ContentAddressedSetting::gc_shards] == 0
        || settings[ContentAddressedSetting::gc_io_concurrency] == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: cas_gc_interval_sec, cas_gc_shards and cas_gc_io_concurrency must be >= 1 "
            "(got {}, {}, {})",
            settings[ContentAddressedSetting::gc_interval_sec].value, settings[ContentAddressedSetting::gc_shards].value,
            settings[ContentAddressedSetting::gc_io_concurrency].value);

    if (settings[ContentAddressedSetting::gc_snapshot_generations_to_keep] == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: cas_gc_snapshot_generations_to_keep = 0 (keep every generation) is no longer "
            "accepted; set a large number instead (got 0)");

    if (settings[ContentAddressedSetting::gc_bulk_delete_chunk_keys] == 0
        || settings[ContentAddressedSetting::gc_bulk_delete_chunk_keys] > 1000)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: gc_bulk_delete_chunk_keys must be between 1 and 1000 (got {})",
            settings[ContentAddressedSetting::gc_bulk_delete_chunk_keys].value);

    if (settings[ContentAddressedSetting::gc_blob_delete_initial_chunk_keys] == 0
        || settings[ContentAddressedSetting::gc_blob_delete_initial_chunk_keys] > 1000)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: gc_blob_delete_initial_chunk_keys must be between 1 and 1000 (got {})",
            settings[ContentAddressedSetting::gc_blob_delete_initial_chunk_keys].value);

    if (settings[ContentAddressedSetting::gc_blob_delete_max_keys_in_flight] == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: gc_blob_delete_max_keys_in_flight must be at least 1 (got {})",
            settings[ContentAddressedSetting::gc_blob_delete_max_keys_in_flight].value);

    /// One store response per round: a larger page costs a second `LIST` for one key.
    if (settings[ContentAddressedSetting::intent_sweep_list_budget_keys] == 0
        || settings[ContentAddressedSetting::intent_sweep_list_budget_keys] > Cas::CasOperation::kCasListPageKeys)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: cas_intent_sweep_list_budget_keys must be between 1 and {} (got {})",
            Cas::CasOperation::kCasListPageKeys, settings[ContentAddressedSetting::intent_sweep_list_budget_keys].value);

    if (settings[ContentAddressedSetting::attempt_timeout_ms] == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: cas_attempt_timeout_ms must be >= 1 (got {})",
            settings[ContentAddressedSetting::attempt_timeout_ms].value);

    if (settings[ContentAddressedSetting::mount_lease_ttl_ms] == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: cas_mount_lease_ttl_ms must be >= 1 (got {})",
            settings[ContentAddressedSetting::mount_lease_ttl_ms].value);

    if (settings[ContentAddressedSetting::mount_lease_ttl_ms] > max_mount_lease_ttl_ms)
    {
        LOG_WARNING(getLogger("ContentAddressedSettings"),
            "content_addressed disk: cas_mount_lease_ttl_ms={} exceeds the maximum of {} ms; using {} ms",
            settings[ContentAddressedSetting::mount_lease_ttl_ms].value, max_mount_lease_ttl_ms, max_mount_lease_ttl_ms);
        settings[ContentAddressedSetting::mount_lease_ttl_ms] = max_mount_lease_ttl_ms;
    }

    if (settings[ContentAddressedSetting::mount_renew_period_ms] == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "content_addressed disk: cas_mount_renew_period_ms must be >= 1 (got {})",
            settings[ContentAddressedSetting::mount_renew_period_ms].value);

    /// The layout subtree identity is explicit and REQUIRED — no default, so an ABSENT key throws a
    /// typed `NO_ELEMENTS_IN_CONFIG` (mirroring the `metadata_type` check in `MetadataStorageFactory`),
    /// distinct from a PRESENT-but-invalid value, which falls through to `validateServerRootId`'s
    /// `BAD_ARGUMENTS` below. `.changed` is exactly "the config had this key" (or a caller set it
    /// explicitly via the subscript operator); an unset field never reaches here as anything but empty.
    if (!settings[ContentAddressedSetting::server_root_id].changed)
        throw Exception(ErrorCodes::NO_ELEMENTS_IN_CONFIG,
            "Expected `cas_server_root_id` in config for a content-addressed disk");

    Cas::validateServerRootId(settings[ContentAddressedSetting::server_root_id].value);

    impl->blob_hash_algo_cached = Cas::parseBlobHashAlgo(settings[ContentAddressedSetting::blob_hash].value);
    impl->staging_backend_cached = ContentAddressedMetadataStorage::parseStagingBackend(settings[ContentAddressedSetting::staging_backend].value);
}

Cas::BlobHashAlgo ContentAddressedSettings::blobHashAlgo() const
{
    return impl->blob_hash_algo_cached;
}

bool ContentAddressedSettings::skipAccessCheck() const
{
    return impl->skip_access_check_cached;
}

std::string ContentAddressedSettings::describeEffective() const
{
    std::string result;
    for (const auto & field : impl->all())
    {
        if (field.getTier() == SettingsTierType::OBSOLETE)
            continue;
        result += fmt::format("{}{}={} ", CAS_KEY_PREFIX, field.getName(), field.getValueString(/*show_secrets=*/ false));
    }
    result += fmt::format("skip_access_check={}", impl->skip_access_check_cached);
    return result;
}

Cas::StagingBackend ContentAddressedSettings::stagingBackend() const
{
    return impl->staging_backend_cached;
}

}
