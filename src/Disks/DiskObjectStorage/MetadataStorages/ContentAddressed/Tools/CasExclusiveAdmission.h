#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasEtag.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <base/types.h>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>

namespace DB::Cas
{

class CasOperation;
class Layout;
class Pool;

/// The lease pair of `gc/state` and the pair of `gc/hb`. Either one moving between reads is a live GC. An absent
/// `gc/state` reads as the never-held lease.
struct GcPairs
{
    GcLease lease;
    std::optional<GcHeartbeat> heartbeat;
};

/// The token each present mount slot had when last read, by server root id.
using SlotTokens = std::map<String, Etag>;

/// How the refusals and progress lines name the tool's run.
struct AdmissionWording
{
    /// Leads each progress line of the wait, as `<step>: ...`.
    std::string_view step;
    /// Ends `changed during ...` and `moved during ...` in a refusal.
    std::string_view activity;
};

/// What the wait observed, for the caller's `recheck`.
struct Admitted
{
    SlotTokens slots;
    GcPairs pairs;
    /// Mount slot keys found by the listing and the catalog.
    size_t slots_listed = 0;
};

/// The larger of 120 s and the disk's `cas_request_window_ms`, since a request a stopped member sent may land that late.
uint64_t defaultAdmissionGraceMs(const Pool & pool);

/// Proves that no member of a stopped pool is alive, for an offline tool that opened it without a slot of its own.
/// A slot that is not terminal is watched on the tool's clock for as long as a dead holder could still write, then
/// fenced as GC fences a dead mount. Every refusal throws `INVALID_STATE` and ends with the caller's `advice`.
/// `op` and `pool` must outlive this object; not thread safe.
class ExclusiveAdmission
{
public:
    using Say = std::function<void(const String &)>;

    ExclusiveAdmission(Pool & pool_, CasOperation & op_, AdmissionWording wording_, uint64_t poll_step_ms_, Say say_);

    /// Watches and fences every live slot, then waits `grace_ms` in which no slot and neither GC pair may move.
    Admitted waitForNoLiveMember(uint64_t grace_ms, std::string_view advice);

    /// Every mount slot key: the listing, and the slot of every server root the catalog names.
    std::set<String> listSlotKeys();

    /// The owner of the GC that moved the lease or the heartbeat since `seen`, if one did.
    std::optional<UInt128> gcOwnerThatMoved(const GcPairs & seen);

    /// Calls `on_change(srid, gone)` for each listed slot whose token differs from `tokens` or that `tokens` lacks, then,
    /// with `gone`, for each slot of `tokens` that is absent.
    void forEachChangedSlot(const SlotTokens & tokens, const std::function<void(const String &, bool)> & on_change);

    /// Both GC pairs and every slot read again: each slot has its token, and no slot appeared or vanished.
    void checkUnchanged(const SlotTokens & tokens, const GcPairs & pairs, std::string_view advice);

    /// `checkUnchanged`, after `gc/state` is checked to be at `state_token` (absent when unset).
    void recheck(const SlotTokens & slots, const GcPairs & pairs, const std::optional<Etag> & state_token, std::string_view advice);

private:
    Pool & pool;
    CasOperation & op;
    const Layout & layout;
    const AdmissionWording wording;
    const uint64_t poll_step_ms;
    const Say say;

    GcPairs readPairs();
    void checkPairs(const GcPairs & seen, std::string_view advice);
    String sridOf(const String & key) const;
    [[noreturn]] void throwSlotChanged(const String & srid, std::string_view advice) const;
    [[noreturn]] void throwGcMoved(UInt128 owner, std::string_view advice) const;
};

}
