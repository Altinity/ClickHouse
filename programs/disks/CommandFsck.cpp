#include <Disks/DiskObjectStorage/DiskObjectStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasFsck.h>
#include <Disks/DiskType.h>
#include <Common/Exception.h>
#include <Common/assert_cast.h>
#include <ICommand.h>
#include <Utils.h>

#include <chrono>
#include <iostream>
#include <optional>

namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int TIMEOUT_EXCEEDED;
}

class CommandFsck final : public ICommand
{
public:
    CommandFsck() : ICommand("CommandFsck")
    {
        command_name = "cas-fsck";
        exits_nonzero_on_error = true;
        description = "Independently verify content-addressed pool reachability and deletion intents. Reads only, "
                      "except `--fix legacy-markers`. "
                      "Exits 1 on a hard finding: a reachable object missing (blobs_missing, manifests_missing_or_mismatched), a hole in a ref-log "
                      "stream (namespaces_chain_broken), a corrupted GC run (gc_runs_corrupted), a malformed key (keys_unparsable), a malformed "
                      "deletion intent (intents_malformed), a deletion intent, its body, a creator's mount slot, a manifest body or the GC "
                      "snapshot that could not be read (checks_failed), or a `pending` GC row whose deletion intent is absent while its body is "
                      "present (blobs_pending_without_intent). The summary line carries `status` and `first_failure_reason`. "
                      "Also exits 1 with TIMEOUT_EXCEEDED when `--partial` cut the scan short at its deadline, "
                      "unless a finding already failed it, and exits 1 when a namespace could not be checked (namespaces_unchecked). "
                      "Blobs with stale references (blobs_with_stale_references) are only checked with `--detail`, and are reported as a note, "
                      "not as an exit code.";
        options_description.add_options()("detail", "list per-object rows (class, key, size, reachable_from)")(
            "timeout", po::value<UInt64>(), "abort the scan after N seconds with a clear error instead of hanging (default 600; 0 = unbounded)")(
            "namespace", po::value<String>(), "scope the scan to namespaces with this prefix (skips the pool-wide "
                                               "physical/pipeline classification; still reports the scoped namespaces' "
                                               "missing objects and orphan-manifest debris as unreferenced)")(
            "partial", "on --timeout, print the counts of finished phases flagged is_partial=1 instead of aborting empty-handed; "
                                                                                                           "counts of unfinished phases are left out, except a nonzero finding, a nonzero namespaces_unchecked and the "
                                                                                                           "counts of a started --fix; "
                                                                                                           "the command still exits 1 with TIMEOUT_EXCEEDED unless a finding already failed it")(
            "fix", po::value<String>(), "repair: `legacy-markers` deletes the `.meta` markers left from the marker protocol "
                                        "(whole-pool scans only; nothing else is ever deleted; not on a local object "
                                        "storage, where `cas-migrate-pool` removes them)")(
            "concurrency", po::value<UInt64>(), "requests in flight while `--fix legacy-markers` removes markers (default 1, "
                                                "which adds no load burst beside live servers)")(
            "verify-intents", "also read every deletion intent and `HEAD` its body (two requests per intent): finds intents "
                              "with other bytes than the record, and counts intents over a current, replaced or absent body; "
                              "without it intents are classified from the listing only; whole-pool scans only");
    }

    void executeImpl(const CommandLineOptions & options, DisksClient & client) override
    {
        const bool detail = options.contains("detail");
        const UInt64 timeout_sec = getValueFromCommandLineOptionsWithDefault<UInt64>(options, "timeout", 600);
        const String namespace_prefix = options.contains("namespace") ? options["namespace"].as<String>() : "";
        const bool partial = options.contains("partial");
        const bool verify_intents = options.contains("verify-intents");
        const UInt64 concurrency = getValueFromCommandLineOptionsWithDefault<UInt64>(options, "concurrency", 1);
        if (concurrency == 0)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "cas-fsck: --concurrency must be at least 1");
        bool fix_legacy_markers = false;
        if (options.contains("fix"))
        {
            const String what = options["fix"].as<String>();
            if (what != "legacy-markers")
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "cas-fsck: unknown --fix '{}'; the only fix is `legacy-markers`", what);
            if (!namespace_prefix.empty())
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "cas-fsck: --fix legacy-markers needs a scan of the whole pool, not --namespace");
            fix_legacy_markers = true;
        }
        if (verify_intents && !namespace_prefix.empty())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "cas-fsck: --verify-intents needs a scan of the whole pool, not --namespace");
        auto disk = client.getCurrentDiskWithPath().getDisk();
        auto * ca = &contentAddressedStorageOf(*disk, "cas-fsck");

        if (!ca->isReadOnly())
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: open the CA disk read-only (<readonly>true</readonly>) so inspection never probes/schedules a live pool");
        /// A read-only local object storage refuses every delete; the migration tool removes markers through a writable
        /// open that mounts nothing.
        if (fix_legacy_markers && assert_cast<DiskObjectStorage &>(*disk).getObjectStorage()->getType() == ObjectStorageType::Local)
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: --fix legacy-markers cannot delete through a read-only local object storage; run `{}`, which "
                "removes the legacy markers of a migrated pool", Cas::kMigratePoolCommandLine);

        /// Progress to stderr so a long scan is visibly working (the reachable=… summary stays on
        /// stdout, machine-parseable). The deadline bounds a slow-but-progressing scan with a clear
        /// error; for a single LIST page stuck in S3-client retries, lower the disk's S3 retry budget.
        Cas::FsckProgress on_progress = [](Cas::FsckProgressStep step, std::string_view phase, std::string_view unit, uint64_t done, double seconds)
        {
            std::cerr << Cas::formatFsckProgress(step, phase, unit, done, seconds) << "\n";
        };
        const Cas::PoolPtr store = ca->store();
        Cas::ToolDeadline deadline;
        if (timeout_sec > 0)
            deadline = Cas::ToolDeadline(store->openRequests(), std::chrono::seconds(timeout_sec), "fsck",
                                         "run against a QUIESCED pool or raise --timeout");

        const Cas::FsckReport report = Cas::runFsck(*store, detail, on_progress, deadline, partial, namespace_prefix, fix_legacy_markers, verify_intents,
                                                     concurrency, /*read_creator_slots=*/true);

        /// Built by `Cas::formatFsckSummary` rather than here, so the line is reachable from a unit test.
        std::cout << Cas::formatFsckSummary(report) << "\n";

        /// A note on a class the scan did not measure would explain a number the summary line omits.
        const bool backlog_measured = Cas::fsckBacklogClassesMeasured(report);
        const bool pending_measured = Cas::fsckPendingClassesMeasured(report);

        /// De-alarm the pipeline classes for humans: on an active pool a nonzero pending/awaiting
        /// count is the ack-floor deletion pipeline working as designed, not a leak. `stale_edge` is
        /// deliberately NOT part of this sentence: those blobs look exactly like an `AwaitingGc`
        /// backlog but will never drain, and being swept into "expected, no action needed" is what
        /// hid them.
        if (const String note = Cas::formatFsckPipelineNote(report); !note.empty())
            std::cout << note << "\n";
        if (report.stale_edge > 0)
            std::cout << "note: " << report.stale_edge
                      << " unreferenced object(s) carry ONLY source edges naming manifests that no longer "
                         "exist: their in-degree can never reach zero, so the incremental GC will never "
                         "reclaim them — NOT expected, investigate (a rebuild of the in-degree state is the "
                         "only way to clear them)\n";
        if (report.unchecked > 0)
            std::cout << "note: " << report.unchecked
                      << " namespace(s) could NOT be proved either way (an unprovable epoch crossing, an "
                         "unreadable record, or a namespace the scan could not examine) — this run says "
                         "nothing about them; under --detail each is listed as an `unchecked` row with its reason, "
                         "and so is every object that looks unreferenced, since such a namespace may reference it\n";
        /// A deletion intent outlives its body until GC's later round, so a missing body is the normal state
        /// of a deleted blob. Saying so keeps `intent_body_gone` from reading as damage.
        if (!report.intents_verified && report.coverage.intents_listed && report.intents_listed > 0)
            std::cout << "note: " << report.intents_listed
                      << " deletion intent(s) were counted from the listing; the bytes of an intent and the body behind it "
                         "are read only with --verify-intents (two requests per intent)\n";
        const bool intents_verified = report.intents_verified && report.coverage.intents_listed;
        if (intents_verified && report.intent_body_gone > 0)
            std::cout << "note: " << report.intent_body_gone
                      << " deletion intent(s) have no body — normal: GC removes an intent in a later round than "
                         "the body, no action needed\n";
        if (intents_verified && report.intent_replaced > 0)
            std::cout << "note: " << report.intent_replaced
                      << " deletion intent(s) name an incarnation that is no longer the body — GC removes each once "
                         "no part references its blob, no action needed\n";
        if (pending_measured && report.pending_intent_absent > 0)
            std::cout << "note: " << report.pending_intent_absent
                      << " `pending` GC row(s) have no deletion intent, but their body is gone or replaced — the row is "
                         "about to become `standing` or to move, nothing is at risk\n";
        if (pending_measured && report.pending_token_rejected > 0)
            std::cout << "note: " << report.pending_token_rejected
                      << " `pending` GC row(s) carry a token with no canonical identity, so no intent key exists for them\n";
        if (backlog_measured && report.standing_present > 0)
            std::cout << "note: " << report.standing_present
                      << " `standing` GC row(s) have their body present again with the same token — GC records it and "
                         "deletes nothing; investigate if it persists\n";
        if (report.legacy_marker > 0)
            std::cout << "note: " << report.legacy_marker
                      << " legacy `.meta` marker(s) are debris of the marker protocol — nothing reads them; "
                         "`cas-fsck --fix legacy-markers` deletes them\n";
        if (report.legacy_markers_deleted > 0)
            std::cout << "note: deleted " << report.legacy_markers_deleted << " legacy `.meta` marker(s)\n";
        if (report.legacy_markers_changed > 0)
            std::cout << "note: " << report.legacy_markers_changed
                      << " legacy `.meta` marker(s) changed between their `HEAD` and the delete and were left; run the fix again\n";
        for (const Cas::FsckCreatingRow & row : report.creating_rows)
            std::cout << Cas::formatFsckCreatingRow(row) << "\n";
        if (backlog_measured && report.unaccounted > 0)
            std::cout << "note: " << report.unaccounted
                      << " object(s) are outside the current GC view — normal only as a transient "
                         "(created+dropped between GC rounds); re-run cas-fsck after the next round and "
                         "investigate any that persist\n";
        /// Not a finding: a canonical namespace-life key whose life is absent from the catalog is the
        /// protocol-produced interval between a fenced GC exact-deleting a `Removing` row and the
        /// perpetual namespace janitor reaching it on a later bounded page (its own deletes are
        /// suppressed for the whole of Stage A). Persistent non-convergence is a leak/liveness question
        /// for `CASGCNamespaceCleanupLeaks` and the `DeleteRemovedNamespaceObjects` GC-log phase, not this scan.
        if (report.namespace_janitor_pending > 0)
            std::cout << "note: " << report.namespace_janitor_pending
                      << " namespace-life object(s) (" << report.namespace_janitor_pending_bytes
                      << " byte(s) across " << report.namespace_janitor_pending_lives
                      << " life/lives) are janitor-pending — their catalog row is already gone, and the "
                         "perpetual namespace janitor is the sole intended reclaimer, but its deletes can "
                         "be deferred (e.g. a destructive-round suppression policy) — not corruption; "
                         "investigate only if the same objects persist across many completed janitor "
                         "cycles (listed as `janitor-pending` rows under --detail)\n";

        if (detail)
        {
            for (const auto & o : report.objects)
            {
                const char * c = "unknown"; // NOLINT(clang-analyzer-deadcode.DeadStores) - defensive fallback if the enum grows
                switch (o.cls)
                {
                    case Cas::FsckClass::Reachable:   c = "reachable"; break;
                    case Cas::FsckClass::Dangling:    c = "missing"; break;
                    case Cas::FsckClass::Unreachable: c = "manifest-unreferenced"; break;
                    case Cas::FsckClass::PendingGc:   c = "pending-gc"; break;
                    case Cas::FsckClass::AwaitingGc:  c = "awaiting-gc"; break;
                    case Cas::FsckClass::Unaccounted: c = "unaccounted"; break;
                    case Cas::FsckClass::StaleEdge:   c = "stale-edge"; break;
                    case Cas::FsckClass::CorruptedRun: c = "corrupted-run"; break;
                    case Cas::FsckClass::ChainBroken: c = "chain-broken"; break;
                    case Cas::FsckClass::Unchecked:   c = "unchecked"; break;
                    case Cas::FsckClass::LifelessKey: c = "key-unparsable"; break;
                    case Cas::FsckClass::JanitorPending: c = "janitor-pending"; break;
                    case Cas::FsckClass::IntentCurrent: c = "intent-current"; break;
                    case Cas::FsckClass::IntentReplaced: c = "intent-replaced"; break;
                    case Cas::FsckClass::IntentBodyGone: c = "intent-body-gone"; break;
                    case Cas::FsckClass::IntentMalformed: c = "intent-malformed"; break;
                    case Cas::FsckClass::IntentUnread: c = "intent-unread"; break;
                    case Cas::FsckClass::PendingWithoutIntent: c = "pending-without-intent"; break;
                    case Cas::FsckClass::PendingIntentAbsent: c = "pending-intent-absent"; break;
                    case Cas::FsckClass::PendingTokenRejected: c = "pending-token-rejected"; break;
                    case Cas::FsckClass::StandingPresent: c = "standing-present"; break;
                    case Cas::FsckClass::LegacyMarker: c = "legacy-marker"; break;
                }
                std::cout << c << "\t" << o.key << "\t" << o.size;
                for (const auto & r : o.reachable_from)
                    std::cout << "\t" << r;
                std::cout << "\n";
            }
        }

        if (report.dangling() > 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS, "cas-fsck: {} reachable object(s) MISSING", report.dangling());
        /// A hole in a ref stream is loss of a different kind: the records above it are unreachable, so
        /// the table's own history is truncated wherever recovery next reads it. Fatal in the summary AND
        /// in the exit code (spec §7) — a verdict only a `--detail` reader would notice is a verdict no
        /// automation acts on.
        if (report.chain_broken > 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: {} namespace(s) have a HOLE in their ref-log stream — an id is absent below a "
                "durable id of the same epoch, which makes a hole impossible without a lost "
                "record; every transaction above the hole is unreachable (positions are listed as "
                "`chain-broken` rows under --detail)", report.chain_broken);
        /// A GC round fails on the same run, so GC cannot advance past it.
        if (report.corrupted_runs > 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: {} GC source-edge run(s) or fold seal(s) are refused as corrupt by a GC round, so GC "
                "cannot advance past them (keys and reasons are listed as `corrupted-run` rows under --detail)",
                report.corrupted_runs);
        /// A key the `Layout` parsers refuse (no current writer can produce it), or a catalog
        /// incarnation that is ambiguous or unreadable, is corruption nothing clears on its own: the
        /// namespace enumeration reports it instead of aborting, which is what makes an exit code
        /// the only signal automation can act on. A COMPLETE, canonical namespace-life key whose life is
        /// simply absent from the catalog is not counted here — see the `janitor-pending` note above.
        if (report.lifeless_keys > 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: {} key(s) under this pool name are malformed or unresolvable — no current "
                "writer could have produced them, or their catalog incarnation is ambiguous/unreadable "
                "(the keys are listed as `key-unparsable` rows under --detail)", report.lifeless_keys);
        /// A key under `blob-intents/` that is no intent key, or an intent with other bytes than the record, is
        /// not something this build writes: GC's confirmation and the reuse read both compare those bytes.
        if (report.intent_malformed > 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: {} object(s) under `blob-intents/` are not deletion intents (the keys are listed as "
                "`intent-malformed` rows under --detail)", report.intent_malformed);
        /// The scan could not answer for an intent or its body: a refused prefix must never read as a clean pool.
        if (report.intent_unread > 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: {} check(s) could not be completed (a deletion intent, its body, a creator's mount slot or the GC snapshot could not be "
                "read), so the pool could not be fully checked; first failure: {}",
                report.intent_unread, report.intent_unread_reason);
        /// `pending` is the one GC state a body is deleted from without re-reading the intent.
        if (report.pending_without_intent > 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: {} `pending` GC row(s) have no deletion intent while their body is present: GC would delete "
                "those bodies without warning any writer. Stop GC on this pool and report it (the keys are listed as "
                "`pending-without-intent` rows under --detail)", report.pending_without_intent);
        /// A finding above has already thrown its own error; exit 0 here would read as "checked".
        if (report.partial)
            throw Exception(
                ErrorCodes::TIMEOUT_EXCEEDED,
                "cas-fsck: the scan was cut short by its deadline and is NOT a clean result: the summary line leaves "
                "out the counts of unfinished phases, except a nonzero finding, a nonzero namespaces_unchecked and the "
                "counts of a started --fix; nonzero findings are lower bounds: {}", report.partial_reason);
        if (report.unchecked > 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-fsck: {} namespace(s) could not be checked and the scan is NOT a clean result (the reasons are listed "
                "as `unchecked` rows under --detail)", report.unchecked);
        /// `blobs_unreferenced` is no finding: it counts every present blob no ref names, and that includes
        /// the GC pipeline's classes and an in-flight build's not-yet-adopted blobs, so a healthy pool under load
        /// is never clean by that measure.
    }
};

CommandPtr makeCommandFsck()
{
    return std::make_shared<DB::CommandFsck>();
}

}
