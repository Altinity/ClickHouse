#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasExclusiveAdmission.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasWriteResult.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasServerRoot.h>
#include <Common/Exception.h>

#include <fmt/format.h>

#include <algorithm>

namespace DB
{
namespace ErrorCodes
{
    extern const int INVALID_STATE;
}
}

namespace DB::Cas
{

namespace
{

constexpr uint64_t kDefaultGraceMs = 120'000;

/// Ten seconds on the tool's clock: a long wait reports before it looks hung, and seldom enough to stay readable.
constexpr uint64_t kProgressEveryMs = 10'000;

MountLease decodeSlot(const String & srid, const Object & object)
{
    try
    {
        return decodeMountLease(object.bytes);
    }
    catch (const Exception & e)
    {
        throw Exception(ErrorCodes::INVALID_STATE,
            "mount slot of server root '{}' cannot be decoded ({}); stop that server and run the tool again", srid, e.message());
    }
}

}

uint64_t defaultAdmissionGraceMs(const Pool & pool)
{
    return std::max(kDefaultGraceMs, pool.poolConfig().cas_request_budget.request_window_ms);
}

ExclusiveAdmission::ExclusiveAdmission(Pool & pool_, CasOperation & op_, AdmissionWording wording_, uint64_t poll_step_ms_, Say say_)
    : pool(pool_)
    , op(op_)
    , layout(pool.layout())
    , wording(wording_)
    , poll_step_ms(poll_step_ms_)
    , say(std::move(say_))
{
}

void ExclusiveAdmission::throwSlotChanged(const String & srid, std::string_view advice) const
{
    throw Exception(ErrorCodes::INVALID_STATE, "mount slot of server root '{}' changed during {}; {}", srid, wording.activity, advice);
}

void ExclusiveAdmission::throwGcMoved(UInt128 owner, std::string_view advice) const
{
    throw Exception(ErrorCodes::INVALID_STATE, "GC lease of owner {} moved during {}; {}", u128ToHex(owner), wording.activity, advice);
}

GcPairs ExclusiveAdmission::readPairs()
{
    GcPairs pairs;
    if (const auto state = op.read(layout.gcStateKey(), Retry::standard()))
        pairs.lease = decodeGcState(state->bytes).lease;
    if (const auto heartbeat = op.read(layout.gcHbKey(), Retry::standard()))
        pairs.heartbeat = decodeGcHeartbeat(heartbeat->bytes);
    return pairs;
}

/// An older GC that created an absent `gc/state` is the new owner.
std::optional<UInt128> ExclusiveAdmission::gcOwnerThatMoved(const GcPairs & seen)
{
    const GcPairs now = readPairs();
    if (now.lease.owner != seen.lease.owner)
        return now.lease.owner;
    if (now.lease.seq != seen.lease.seq)
        return seen.lease.owner;
    if (now.heartbeat.has_value() != seen.heartbeat.has_value()
        || (seen.heartbeat && (now.heartbeat->owner != seen.heartbeat->owner || now.heartbeat->hb_seq != seen.heartbeat->hb_seq)))
        return seen.heartbeat ? seen.heartbeat->owner : now.heartbeat->owner;
    return std::nullopt;
}

void ExclusiveAdmission::checkPairs(const GcPairs & seen, std::string_view advice)
{
    if (const auto owner = gcOwnerThatMoved(seen))
        throwGcMoved(*owner, advice);
}

/// A namespace path does not say where its server root id ends, so each leading run of its segments is a candidate root.
std::set<String> ExclusiveAdmission::listSlotKeys()
{
    std::set<String> keys;
    op.forEachListedKey(layout.serverRootsPrefix(), [&](const ListedKey & listed)
    {
        if (listed.key.ends_with("/mount"))
            keys.insert(listed.key);
        return true;
    }, Retry::standard());

    const CasRefCatalog::Snapshot catalog = CasRefCatalog::read(op, layout);
    std::set<String> roots;
    for (const CatalogEntry & entry : catalog.catalog.entries)
    {
        const String & ns = entry.ns.string();
        for (size_t slash = ns.find('/'); slash != String::npos; slash = ns.find('/', slash + 1))
            roots.insert(ns.substr(0, slash));
        roots.insert(ns);
        if (entry.creator)
            roots.insert(entry.creator->server_root_id);
    }
    for (const String & root : roots)
    {
        const String key = layout.mountKey(root);
        if (!keys.contains(key) && op.head(key, Retry::standard()))
            keys.insert(key);
    }
    return keys;
}

String ExclusiveAdmission::sridOf(const String & key) const
{
    const String prefix = layout.serverRootsPrefix();
    return key.substr(prefix.size(), key.size() - prefix.size() - std::string_view("/mount").size());
}

/// Watch, fence, then the grace interval, then everything again.
Admitted ExclusiveAdmission::waitForNoLiveMember(uint64_t grace_ms, std::string_view advice)
{
    const GcPairs pairs = readPairs();

    struct Watched
    {
        String key;
        Etag etag;
        MountLease body;
        uint64_t first_seen_ms;
        uint64_t threshold_ms;
    };
    SlotTokens tokens;
    std::map<String, Watched> watched;
    const uint64_t observer_lease_ms = static_cast<uint64_t>(pool.poolConfig().mount_lease_ttl_ms.count());
    const std::set<String> slot_keys = listSlotKeys();
    for (const String & key : slot_keys)
    {
        const String srid = sridOf(key);
        const std::optional<Object> got = op.read(key, Retry::standard());
        if (!got)
            continue;
        const MountLease body = decodeSlot(srid, *got);
        if (body.gc_fenced || body.isCleanRelease())
        {
            tokens.emplace(srid, got->etag);
            continue;
        }
        const uint64_t threshold_ms = mountObservationThresholdMs(observer_lease_ms, declaredMountLeaseMs(body), poll_step_ms);
        say(fmt::format("{}: server root '{}' holds a mount lease; it is fenced if it does not renew for {} ms", wording.step, srid,
            threshold_ms));
        watched.emplace(srid, Watched{key, got->etag, body, pool.bootMsNow(), threshold_ms});
    }

    uint64_t fenced = 0;
    uint64_t last_progress_ms = pool.bootMsNow();
    while (!watched.empty())
    {
        op.sleepFor(poll_step_ms);
        /// Taken before the reads: it can confirm that a token held, never date a sighting.
        const uint64_t sample_ms = pool.bootMsNow();
        if (sample_ms >= last_progress_ms + kProgressEveryMs)
        {
            last_progress_ms = sample_ms;
            say(fmt::format("{}: {} mount slot(s) still watched", wording.step, watched.size()));
        }
        for (auto it = watched.begin(); it != watched.end();)
        {
            Watched & slot = it->second;
            const std::optional<Object> got = op.read(slot.key, Retry::standard());
            if (!got || !identicalToken(got->etag, slot.etag))
                throwSlotChanged(it->first, advice);
            if (sample_ms < slot.first_seen_ms || sample_ms - slot.first_seen_ms < slot.threshold_ms)
            {
                ++it;
                continue;
            }
            WriteResult fence = op.replace(slot.key, encodeMountLease(slot.body.fencedCopy()), slot.etag, Retry::standard());
            if (std::holds_alternative<Conflict>(fence))
                throwSlotChanged(it->first, advice);
            const std::optional<Etag> fenced_token = orThrow(std::move(fence), fmt::format("CAS fence of mount slot '{}'", slot.key));
            if (!fenced_token)
                throw Exception(ErrorCodes::INVALID_STATE, "CAS fence of mount slot '{}' reported no token", slot.key);
            tokens.emplace(it->first, *fenced_token);
            ++fenced;
            say(fmt::format("{}: server root '{}' fenced", wording.step, it->first));
            it = watched.erase(it);
        }
    }

    say(fmt::format("{}: waiting {} ms in which no mount slot and no GC lease may move", wording.step, grace_ms));
    op.sleepFor(grace_ms);
    checkUnchanged(tokens, pairs, advice);
    say(fmt::format("{}: {} mount slot(s), {} fenced; no slot and no GC lease moved in {} ms", wording.step, slot_keys.size(), fenced,
        grace_ms));
    return Admitted{.slots = std::move(tokens), .pairs = pairs, .slots_listed = slot_keys.size()};
}

/// Reads every listed slot in order and reports each change as soon as it is seen.
void ExclusiveAdmission::forEachChangedSlot(const SlotTokens & tokens, const std::function<void(const String &, bool)> & on_change)
{
    std::set<String> present;
    for (const String & key : listSlotKeys())
    {
        const String srid = sridOf(key);
        const std::optional<Object> got = op.read(key, Retry::standard());
        if (!got)
            continue;
        present.insert(srid);
        const auto it = tokens.find(srid);
        if (it == tokens.end() || !sameVersion(got->etag, it->second))
            on_change(srid, /*gone=*/ false);
    }
    for (const auto & [srid, token] : tokens)
        if (!present.contains(srid))
            on_change(srid, /*gone=*/ true);
}

void ExclusiveAdmission::checkUnchanged(const SlotTokens & tokens, const GcPairs & pairs, std::string_view advice)
{
    checkPairs(pairs, advice);
    forEachChangedSlot(tokens, [&](const String & srid, bool /*gone*/) { throwSlotChanged(srid, advice); });
}

void ExclusiveAdmission::recheck(const SlotTokens & slots, const GcPairs & pairs, const std::optional<Etag> & state_token,
                                 std::string_view advice)
{
    const std::optional<Object> stored_state = op.read(layout.gcStateKey(), Retry::standard());
    if (stored_state.has_value() != state_token.has_value() || (stored_state && !sameVersion(stored_state->etag, *state_token)))
        throwGcMoved(stored_state ? decodeGcState(stored_state->bytes).lease.owner : pairs.lease.owner, advice);
    checkUnchanged(slots, pairs, advice);
}

}
