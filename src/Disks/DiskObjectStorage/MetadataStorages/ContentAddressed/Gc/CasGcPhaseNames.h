#pragma once
#include <base/types.h>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>

/// Names of the GC phases and of their `phase_metrics` keys in `system.cas_gc_log` and `system.cas_gc`.
/// The docs page of `system.cas_gc_log` says what each key counts.
namespace DB::Cas
{

/// In the order a folding round runs them, then the phase only the baseline rebuild runs.
enum class GcPhase : uint8_t
{
    AcquireLease,
    ReconcileNamespaceCatalog,
    CheckMountLeases,
    PlanFold,
    LoadParentRuns,
    GroupRefObjects,
    LoadFoldState,
    ReadRefChanges,
    ListDeletionIntents,
    ReduceBlobReferences,
    WriteFoldSeal,
    WritePoolStatistics,
    DeleteScheduledBlobs,
    CommitRound,
    ReclaimUnusedGenerations,
    DeleteRemovedPartManifests,
    DeleteOrphanManifests,
    DeleteRemovedNamespaceObjects,
    DeleteFoldedRefObjects,
    /// The baseline rebuild's replay of every life's owners, in place of the fold's intake and reduce.
    ReplayOwners,
};

constexpr const char * gcPhaseName(GcPhase phase)
{
    switch (phase)
    {
        case GcPhase::AcquireLease: return "AcquireLease";
        case GcPhase::ReconcileNamespaceCatalog: return "ReconcileNamespaceCatalog";
        case GcPhase::CheckMountLeases: return "CheckMountLeases";
        case GcPhase::PlanFold: return "PlanFold";
        case GcPhase::LoadParentRuns: return "LoadParentRuns";
        case GcPhase::GroupRefObjects: return "GroupRefObjects";
        case GcPhase::LoadFoldState: return "LoadFoldState";
        case GcPhase::ReadRefChanges: return "ReadRefChanges";
        case GcPhase::ListDeletionIntents: return "ListDeletionIntents";
        case GcPhase::ReduceBlobReferences: return "ReduceBlobReferences";
        case GcPhase::WriteFoldSeal: return "WriteFoldSeal";
        case GcPhase::WritePoolStatistics: return "WritePoolStatistics";
        case GcPhase::DeleteScheduledBlobs: return "DeleteScheduledBlobs";
        case GcPhase::CommitRound: return "CommitRound";
        case GcPhase::ReclaimUnusedGenerations: return "ReclaimUnusedGenerations";
        case GcPhase::DeleteRemovedPartManifests: return "DeleteRemovedPartManifests";
        case GcPhase::DeleteOrphanManifests: return "DeleteOrphanManifests";
        case GcPhase::DeleteRemovedNamespaceObjects: return "DeleteRemovedNamespaceObjects";
        case GcPhase::DeleteFoldedRefObjects: return "DeleteFoldedRefObjects";
        case GcPhase::ReplayOwners: return "ReplayOwners";
    }
    return "";
}

enum class GcRoundKind : uint8_t
{
    Folding,
    Rebuild,
};

/// The phases of each round kind in the order they run. A round can end before the last one.
inline constexpr GcPhase kFoldingRoundPhases[] = {
    GcPhase::AcquireLease, GcPhase::ReconcileNamespaceCatalog, GcPhase::CheckMountLeases, GcPhase::PlanFold,
    GcPhase::LoadParentRuns, GcPhase::GroupRefObjects, GcPhase::LoadFoldState, GcPhase::ReadRefChanges,
    GcPhase::ListDeletionIntents, GcPhase::ReduceBlobReferences, GcPhase::WriteFoldSeal, GcPhase::WritePoolStatistics,
    GcPhase::DeleteScheduledBlobs, GcPhase::CommitRound, GcPhase::ReclaimUnusedGenerations,
    GcPhase::DeleteRemovedPartManifests, GcPhase::DeleteOrphanManifests, GcPhase::DeleteRemovedNamespaceObjects,
    GcPhase::DeleteFoldedRefObjects};
inline constexpr GcPhase kRebuildRoundPhases[] = {
    GcPhase::AcquireLease, GcPhase::ReconcileNamespaceCatalog, GcPhase::ReplayOwners, GcPhase::CheckMountLeases,
    GcPhase::WriteFoldSeal, GcPhase::WritePoolStatistics, GcPhase::CommitRound};

constexpr std::span<const GcPhase> gcRoundPhases(GcRoundKind kind)
{
    return kind == GcRoundKind::Rebuild ? std::span<const GcPhase>(kRebuildRoundPhases)
                                        : std::span<const GcPhase>(kFoldingRoundPhases);
}

/// Position of `phase` in the phase list of `kind`, from 1; 0 when that kind does not run it.
constexpr uint8_t gcPhaseNumber(GcPhase phase, GcRoundKind kind)
{
    const std::span<const GcPhase> phases = gcRoundPhases(kind);
    for (size_t i = 0; i < phases.size(); ++i)
        if (phases[i] == phase)
            return static_cast<uint8_t>(i + 1);
    return 0;
}

/// One namespace for every phase, so a name has one meaning wherever it appears.
namespace GcKey
{
/// Published in `phase_metrics` of `system.cas_gc_log` and `system.cas_gc`; the docs page lists each.
inline constexpr const char * removing_rows_erased = "removing_rows_erased";
inline constexpr const char * creating_rows_cancelled = "creating_rows_cancelled";

inline constexpr const char * mounts_live = "mounts_live";
inline constexpr const char * mounts_released = "mounts_released";
inline constexpr const char * mounts_already_fenced = "mounts_already_fenced";

inline constexpr const char * namespaces_changed = "namespaces_changed";
inline constexpr const char * ref_log_keys_listed = "ref_log_keys_listed";
inline constexpr const char * ref_keys_listed = "ref_keys_listed";

inline constexpr const char * ref_logs_applied = "ref_logs_applied";
inline constexpr const char * namespaces_with_folded_logs = "namespaces_with_folded_logs";
inline constexpr const char * namespaces_newly_held = "namespaces_newly_held";
inline constexpr const char * namespace_removals_folded = "namespace_removals_folded";
inline constexpr const char * checkpoint_reads_ahead = "checkpoint_reads_ahead";
inline constexpr const char * checkpoint_reads_ahead_used = "checkpoint_reads_ahead_used";
inline constexpr const char * checkpoint_reads_inline = "checkpoint_reads_inline";
inline constexpr const char * checkpoint_wait_microseconds = "checkpoint_wait_microseconds";
inline constexpr const char * ref_log_reads_ahead = "ref_log_reads_ahead";
inline constexpr const char * ref_log_reads_ahead_used = "ref_log_reads_ahead_used";
inline constexpr const char * ref_log_reads_inline = "ref_log_reads_inline";
inline constexpr const char * ref_log_wait_microseconds = "ref_log_wait_microseconds";
inline constexpr const char * manifest_reads_ahead = "manifest_reads_ahead";
inline constexpr const char * manifest_reads_ahead_used = "manifest_reads_ahead_used";
inline constexpr const char * manifest_reads_inline = "manifest_reads_inline";
inline constexpr const char * manifest_wait_microseconds = "manifest_wait_microseconds";

inline constexpr const char * intent_keys_listed = "intent_keys_listed";
inline constexpr const char * blobs_nominated = "blobs_nominated";
inline constexpr const char * intent_keys_unparsed = "intent_keys_unparsed";

inline constexpr const char * blob_deletes_decided = "blob_deletes_decided";
inline constexpr const char * intents_adopted = "intents_adopted";
inline constexpr const char * blobs_spared_by_merge = "blobs_spared_by_merge";
inline constexpr const char * is_frontier_complete = "is_frontier_complete";
inline constexpr const char * is_parent_unconfirmed = "is_parent_unconfirmed";
inline constexpr const char * candidate_head_takes = "candidate_head_takes";
inline constexpr const char * pending_head_reads_issued = "pending_head_reads_issued";
inline constexpr const char * pending_head_takes = "pending_head_takes";
inline constexpr const char * pending_head_hinted_at_settle = "pending_head_hinted_at_settle";
inline constexpr const char * spare_head_reads_ahead = "spare_head_reads_ahead";
inline constexpr const char * spare_head_reads_ahead_used = "spare_head_reads_ahead_used";
inline constexpr const char * spare_head_reads_inline = "spare_head_reads_inline";
inline constexpr const char * spare_head_hinted_at_settle = "spare_head_hinted_at_settle";
inline constexpr const char * reduce_wait_microseconds = "reduce_wait_microseconds";
inline constexpr const char * retirements_matched = "retirements_matched";

inline constexpr const char * seal_bytes = "seal_bytes";

inline constexpr const char * statistics_bytes = "statistics_bytes";
inline constexpr const char * is_statistics_written = "is_statistics_written";
inline constexpr const char * gc_shards_without_counts = "gc_shards_without_counts";
inline constexpr const char * is_blob_sums_known = "is_blob_sums_known";
inline constexpr const char * is_manifest_sums_known = "is_manifest_sums_known";

inline constexpr const char * blob_delete_jobs_scheduled = "blob_delete_jobs_scheduled";
inline constexpr const char * blob_delete_errors = "blob_delete_errors";
inline constexpr const char * delete_chunks = "delete_chunks";
inline constexpr const char * delete_chunk_jobs_failed = "delete_chunk_jobs_failed";
inline constexpr const char * delete_chunk_job_schedule_failures = "delete_chunk_job_schedule_failures";
inline constexpr const char * delete_blob_attempts_no_response = "delete_blob_attempts_no_response";
inline constexpr const char * delete_blob_keys_resent = "delete_blob_keys_resent";
inline constexpr const char * delete_blob_keys_per_chunk = "delete_blob_keys_per_chunk";
inline constexpr const char * delete_blob_keys_ceiling = "delete_blob_keys_ceiling";
inline constexpr const char * delete_blob_throttle_answers = "delete_blob_throttle_answers";
inline constexpr const char * delete_blob_wave_microseconds = "delete_blob_wave_microseconds";
inline constexpr const char * delete_intent_requests = "delete_intent_requests";
inline constexpr const char * delete_intent_attempts = "delete_intent_attempts";
inline constexpr const char * delete_intent_keys_confirmed = "delete_intent_keys_confirmed";
inline constexpr const char * delete_intent_keys_per_chunk = "delete_intent_keys_per_chunk";
inline constexpr const char * delete_intent_keys_ceiling = "delete_intent_keys_ceiling";
inline constexpr const char * delete_intent_size_reductions = "delete_intent_size_reductions";
inline constexpr const char * delete_intent_microseconds = "delete_intent_microseconds";
inline constexpr const char * outcome_rows_dropped = "outcome_rows_dropped";

inline constexpr const char * generations_reclaim_attempted = "generations_reclaim_attempted";
inline constexpr const char * objects_delete_attempted = "objects_delete_attempted";

inline constexpr const char * manifest_deletes_attempted = "manifest_deletes_attempted";

inline constexpr const char * manifest_keys_listed = "manifest_keys_listed";
inline constexpr const char * orphan_manifests_deleted = "orphan_manifests_deleted";
inline constexpr const char * manifests_undecodable = "manifests_undecodable";
inline constexpr const char * orphan_manifests_retained = "orphan_manifests_retained";

inline constexpr const char * namespaces_with_cleanup_evidence = "namespaces_with_cleanup_evidence";
inline constexpr const char * removed_namespace_objects_listed = "removed_namespace_objects_listed";
inline constexpr const char * removed_namespace_objects_deleted = "removed_namespace_objects_deleted";
inline constexpr const char * removed_namespace_objects_leaked = "removed_namespace_objects_leaked";
inline constexpr const char * is_time_budget_exhausted = "is_time_budget_exhausted";

inline constexpr const char * ref_objects_planned = "ref_objects_planned";
inline constexpr const char * ref_objects_deleted = "ref_objects_deleted";
inline constexpr const char * namespaces_skipped = "namespaces_skipped";
inline constexpr const char * is_stopped_by_lease_move = "is_stopped_by_lease_move";
inline constexpr const char * is_stopped_by_unverified_authority = "is_stopped_by_unverified_authority";

inline constexpr const char * namespaces_read = "namespaces_read";
inline constexpr const char * gc_shards = "gc_shards";
inline constexpr const char * refs_committed = "refs_committed";
inline constexpr const char * precommits_live = "precommits_live";
inline constexpr const char * blob_references = "blob_references";
inline constexpr const char * adopted_seal_generation = "adopted_seal_generation";
inline constexpr const char * is_forced = "is_forced";
inline constexpr const char * is_baseline_absent = "is_baseline_absent";

/// Recorded for tests and never published.
inline constexpr const char * is_row_decision_due = "is_row_decision_due";
inline constexpr const char * is_orphan_sweep_due = "is_orphan_sweep_due";
inline constexpr const char * is_orphan_sweep_waiting_for_clock = "is_orphan_sweep_waiting_for_clock";
inline constexpr const char * removed_namespace_ref_lives_listed = "removed_namespace_ref_lives_listed";
inline constexpr const char * walk_plan_namespaces = "walk_plan_namespaces";
inline constexpr const char * parent_namespaces_dropped = "parent_namespaces_dropped";
inline constexpr const char * listed_ref_lives_dropped = "listed_ref_lives_dropped";
inline constexpr const char * listed_tails_dropped = "listed_tails_dropped";
inline constexpr const char * rounds_deferred_before = "rounds_deferred_before";

inline constexpr const char * parent_seal_runs = "parent_seal_runs";

inline constexpr const char * namespaces_with_ref_objects = "namespaces_with_ref_objects";
inline constexpr const char * is_ref_folding_aborted = "is_ref_folding_aborted";

inline constexpr const char * parent_namespaces = "parent_namespaces";

inline constexpr const char * ref_logs_accounted = "ref_logs_accounted";
inline constexpr const char * deltas_emitted = "deltas_emitted";
inline constexpr const char * held_namespaces_not_listed = "held_namespaces_not_listed";
inline constexpr const char * namespaces_tail_advanced = "namespaces_tail_advanced";
inline constexpr const char * namespaces_tail_unchanged = "namespaces_tail_unchanged";
inline constexpr const char * namespaces_tail_below_cursor = "namespaces_tail_below_cursor";
inline constexpr const char * catalog_rows = "catalog_rows";
inline constexpr const char * is_catalog_empty = "is_catalog_empty";
inline constexpr const char * quiet_namespaces_probed = "quiet_namespaces_probed";
inline constexpr const char * namespaces_unprobed_over_budget = "namespaces_unprobed_over_budget";
inline constexpr const char * ref_log_absent_reads = "ref_log_absent_reads";
inline constexpr const char * tombstones_crossed = "tombstones_crossed";
inline constexpr const char * checkpoint_takes_waited = "checkpoint_takes_waited";
inline constexpr const char * checkpoint_between_takes_microseconds = "checkpoint_between_takes_microseconds";
inline constexpr const char * ref_log_takes_waited = "ref_log_takes_waited";
inline constexpr const char * ref_log_between_takes_microseconds = "ref_log_between_takes_microseconds";
inline constexpr const char * manifest_takes_waited = "manifest_takes_waited";
inline constexpr const char * manifest_between_takes_microseconds = "manifest_between_takes_microseconds";
inline constexpr const char * cold_cursor_resolves = "cold_cursor_resolves";
inline constexpr const char * cold_cursor_resolve_microseconds = "cold_cursor_resolve_microseconds";

inline constexpr const char * is_intent_sweep_wrapped = "is_intent_sweep_wrapped";

inline constexpr const char * gc_shards_carried = "gc_shards_carried";
inline constexpr const char * intent_nominations_waiting = "intent_nominations_waiting";
inline constexpr const char * read_ahead_blobs = "read_ahead_blobs";
inline constexpr const char * seal_blobs_condemned = "seal_blobs_condemned";

inline constexpr const char * seal_runs = "seal_runs";
inline constexpr const char * seal_namespaces = "seal_namespaces";

inline constexpr const char * is_parent_statistics_loaded = "is_parent_statistics_loaded";

inline constexpr const char * generations_visited = "generations_visited";
inline constexpr const char * retention_cursor_generation = "retention_cursor_generation";

inline constexpr const char * is_deletion_suppressed = "is_deletion_suppressed";

inline constexpr const char * delete_requests = "delete_requests";

inline constexpr const char * is_manifest_page_listed = "is_manifest_page_listed";
inline constexpr const char * is_manifest_sweep_wrapped = "is_manifest_sweep_wrapped";
inline constexpr const char * orphan_manifests_skipped = "orphan_manifests_skipped";
inline constexpr const char * retained_no_coverage = "retained_no_coverage";
inline constexpr const char * retained_hold = "retained_hold";
inline constexpr const char * retained_unconsumed_seal = "retained_unconsumed_seal";
inline constexpr const char * retained_tail_removal = "retained_tail_removal";
inline constexpr const char * retained_work_budget = "retained_work_budget";

inline constexpr const char * removed_namespace_pages = "removed_namespace_pages";

/// Reported in the live progress of a phase for tests, never recorded or published: the `RoundFinish` row of
/// `system.cas_gc_log` has them as columns.
inline constexpr const char * blobs_newly_condemned = "blobs_newly_condemned";
inline constexpr const char * blob_deletes_answered = "blob_deletes_answered";
inline constexpr const char * manifests_deleted = "manifests_deleted";
}

/// The `phase_metrics` keys of one read family of `GcReadAhead`.
struct ReadFamilyKeys
{
    const char * reads_ahead;
    const char * reads_ahead_used;
    const char * reads_inline;
    const char * wait_microseconds;
};

inline constexpr ReadFamilyKeys checkpoint_read_keys{GcKey::checkpoint_reads_ahead, GcKey::checkpoint_reads_ahead_used,
    GcKey::checkpoint_reads_inline, GcKey::checkpoint_wait_microseconds};
inline constexpr ReadFamilyKeys ref_log_read_keys{GcKey::ref_log_reads_ahead, GcKey::ref_log_reads_ahead_used,
    GcKey::ref_log_reads_inline, GcKey::ref_log_wait_microseconds};
inline constexpr ReadFamilyKeys manifest_read_keys{GcKey::manifest_reads_ahead, GcKey::manifest_reads_ahead_used,
    GcKey::manifest_reads_inline, GcKey::manifest_wait_microseconds};

/// The `phase_metrics` keys of a phase that `system.cas_gc_log` and `system.cas_gc` publish.
inline std::span<const char * const> gcPublishedPhaseKeys(GcPhase phase)
{
    using namespace GcKey;
    static constexpr const char * reconcile[] = {removing_rows_erased, creating_rows_cancelled};
    static constexpr const char * mounts[] = {mounts_live, mounts_released, mounts_already_fenced};
    static constexpr const char * plan[] = {namespaces_changed, ref_log_keys_listed, ref_keys_listed};
    static constexpr const char * intake[] = {
        ref_logs_applied, namespaces_with_folded_logs, namespaces_newly_held, namespace_removals_folded,
        checkpoint_reads_ahead, checkpoint_reads_ahead_used, checkpoint_reads_inline, checkpoint_wait_microseconds,
        ref_log_reads_ahead, ref_log_reads_ahead_used, ref_log_reads_inline, ref_log_wait_microseconds,
        manifest_reads_ahead, manifest_reads_ahead_used, manifest_reads_inline, manifest_wait_microseconds};
    static constexpr const char * intents[] = {intent_keys_listed, blobs_nominated, intent_keys_unparsed};
    static constexpr const char * reduce[] = {
        blob_deletes_decided, intents_adopted, blobs_spared_by_merge, is_frontier_complete, is_parent_unconfirmed,
        candidate_head_takes, pending_head_reads_issued, pending_head_takes, pending_head_hinted_at_settle,
        spare_head_reads_ahead, spare_head_reads_ahead_used, spare_head_reads_inline, spare_head_hinted_at_settle,
        reduce_wait_microseconds, retirements_matched};
    static constexpr const char * seal[] = {seal_bytes};
    static constexpr const char * statistics[] = {
        statistics_bytes, is_statistics_written, gc_shards_without_counts, is_blob_sums_known, is_manifest_sums_known};
    static constexpr const char * blob_deletes[] = {
        blob_delete_jobs_scheduled, blob_delete_errors, delete_chunks, delete_chunk_jobs_failed,
        delete_chunk_job_schedule_failures, delete_blob_attempts_no_response, delete_blob_keys_resent,
        delete_blob_keys_per_chunk, delete_blob_keys_ceiling, delete_blob_throttle_answers,
        delete_blob_wave_microseconds, delete_intent_requests, delete_intent_attempts, delete_intent_keys_confirmed,
        delete_intent_keys_per_chunk, delete_intent_keys_ceiling, delete_intent_size_reductions,
        delete_intent_microseconds, outcome_rows_dropped};
    static constexpr const char * reclaim[] = {generations_reclaim_attempted, objects_delete_attempted};
    static constexpr const char * part_manifests[] = {manifest_deletes_attempted};
    static constexpr const char * orphans[] = {
        manifest_keys_listed, orphan_manifests_deleted, manifests_undecodable, orphan_manifests_retained};
    static constexpr const char * namespaces[] = {
        namespaces_with_cleanup_evidence, removed_namespace_pages, removed_namespace_objects_listed,
        removed_namespace_objects_deleted, removed_namespace_objects_leaked, is_time_budget_exhausted};
    static constexpr const char * ref_objects[] = {
        ref_objects_planned, ref_objects_deleted, namespaces_skipped, is_stopped_by_lease_move,
        is_stopped_by_unverified_authority};
    static constexpr const char * replay[] = {
        namespaces_read, gc_shards, refs_committed, precommits_live, blob_references, adopted_seal_generation,
        is_forced, is_baseline_absent};

    switch (phase)
    {
        case GcPhase::AcquireLease: return {};
        case GcPhase::ReconcileNamespaceCatalog: return reconcile;
        case GcPhase::CheckMountLeases: return mounts;
        case GcPhase::PlanFold: return plan;
        case GcPhase::LoadParentRuns: return {};
        case GcPhase::GroupRefObjects: return {};
        case GcPhase::LoadFoldState: return {};
        case GcPhase::ReadRefChanges: return intake;
        case GcPhase::ListDeletionIntents: return intents;
        case GcPhase::ReduceBlobReferences: return reduce;
        case GcPhase::WriteFoldSeal: return seal;
        case GcPhase::WritePoolStatistics: return statistics;
        case GcPhase::DeleteScheduledBlobs: return blob_deletes;
        case GcPhase::CommitRound: return {};
        case GcPhase::ReclaimUnusedGenerations: return reclaim;
        case GcPhase::DeleteRemovedPartManifests: return part_manifests;
        case GcPhase::DeleteOrphanManifests: return orphans;
        case GcPhase::DeleteRemovedNamespaceObjects: return namespaces;
        case GcPhase::DeleteFoldedRefObjects: return ref_objects;
        case GcPhase::ReplayOwners: return replay;
    }
    return {};
}

/// The `phase_metrics` keys a phase records: every published key but `orphan_manifests_retained`, which publication
/// computes, and the internal keys.
inline std::span<const char * const> gcPhaseKeys(GcPhase phase)
{
    using namespace GcKey;
    static constexpr const char * reconcile[] = {removing_rows_erased, creating_rows_cancelled};
    static constexpr const char * mounts[] = {mounts_live, mounts_released, mounts_already_fenced};
    static constexpr const char * plan[] = {
        namespaces_changed, ref_log_keys_listed, ref_keys_listed, is_row_decision_due, is_orphan_sweep_due,
        is_orphan_sweep_waiting_for_clock, removed_namespace_ref_lives_listed, walk_plan_namespaces,
        parent_namespaces_dropped, listed_ref_lives_dropped, listed_tails_dropped, rounds_deferred_before};
    static constexpr const char * parent_runs[] = {parent_seal_runs};
    static constexpr const char * group[] = {namespaces_with_ref_objects, is_ref_folding_aborted};
    static constexpr const char * fold_state[] = {parent_namespaces};
    static constexpr const char * intake[] = {
        ref_logs_applied, namespaces_with_folded_logs, namespaces_newly_held, namespace_removals_folded,
        checkpoint_reads_ahead, checkpoint_reads_ahead_used, checkpoint_reads_inline, checkpoint_wait_microseconds,
        ref_log_reads_ahead, ref_log_reads_ahead_used, ref_log_reads_inline, ref_log_wait_microseconds,
        manifest_reads_ahead, manifest_reads_ahead_used, manifest_reads_inline, manifest_wait_microseconds,
        ref_logs_accounted, deltas_emitted, held_namespaces_not_listed, namespaces_tail_advanced,
        namespaces_tail_unchanged, namespaces_tail_below_cursor, catalog_rows, is_catalog_empty,
        quiet_namespaces_probed, namespaces_unprobed_over_budget, ref_log_absent_reads, tombstones_crossed,
        checkpoint_takes_waited, checkpoint_between_takes_microseconds, ref_log_takes_waited,
        ref_log_between_takes_microseconds, manifest_takes_waited, manifest_between_takes_microseconds,
        cold_cursor_resolves, cold_cursor_resolve_microseconds};
    static constexpr const char * intents[] = {
        intent_keys_listed, blobs_nominated, intent_keys_unparsed, is_intent_sweep_wrapped};
    static constexpr const char * reduce[] = {
        blob_deletes_decided, intents_adopted, blobs_spared_by_merge, is_frontier_complete, is_parent_unconfirmed,
        candidate_head_takes, pending_head_reads_issued, pending_head_takes, pending_head_hinted_at_settle,
        spare_head_reads_ahead, spare_head_reads_ahead_used, spare_head_reads_inline, spare_head_hinted_at_settle,
        reduce_wait_microseconds, retirements_matched, gc_shards_carried, intent_nominations_waiting, read_ahead_blobs,
        seal_blobs_condemned};
    static constexpr const char * seal[] = {seal_bytes, seal_runs, seal_namespaces};
    static constexpr const char * statistics[] = {
        statistics_bytes, is_statistics_written, gc_shards_without_counts, is_blob_sums_known, is_manifest_sums_known,
        is_parent_statistics_loaded};
    static constexpr const char * blob_deletes[] = {
        blob_delete_jobs_scheduled, blob_delete_errors, delete_chunks, delete_chunk_jobs_failed,
        delete_chunk_job_schedule_failures, delete_blob_attempts_no_response, delete_blob_keys_resent,
        delete_blob_keys_per_chunk, delete_blob_keys_ceiling, delete_blob_throttle_answers,
        delete_blob_wave_microseconds, delete_intent_requests, delete_intent_attempts, delete_intent_keys_confirmed,
        delete_intent_keys_per_chunk, delete_intent_keys_ceiling, delete_intent_size_reductions,
        delete_intent_microseconds, outcome_rows_dropped};
    static constexpr const char * commit[] = {generations_visited, retention_cursor_generation};
    static constexpr const char * reclaim[] = {
        generations_reclaim_attempted, objects_delete_attempted, is_deletion_suppressed};
    static constexpr const char * part_manifests[] = {
        manifest_deletes_attempted, delete_requests, is_deletion_suppressed};
    static constexpr const char * orphans[] = {
        manifest_keys_listed, orphan_manifests_deleted, manifests_undecodable, is_manifest_page_listed,
        is_manifest_sweep_wrapped, is_deletion_suppressed, orphan_manifests_skipped, retained_no_coverage,
        retained_hold, retained_unconsumed_seal, retained_tail_removal, retained_work_budget};
    static constexpr const char * namespaces[] = {
        namespaces_with_cleanup_evidence, removed_namespace_objects_listed, removed_namespace_objects_deleted,
        removed_namespace_objects_leaked, is_time_budget_exhausted, is_deletion_suppressed, removed_namespace_pages,
        delete_requests};
    static constexpr const char * ref_objects[] = {
        ref_objects_planned, ref_objects_deleted, namespaces_skipped, is_stopped_by_lease_move,
        is_stopped_by_unverified_authority, is_deletion_suppressed};
    static constexpr const char * replay[] = {
        namespaces_read, gc_shards, refs_committed, precommits_live, blob_references, adopted_seal_generation,
        is_forced, is_baseline_absent};

    switch (phase)
    {
        case GcPhase::AcquireLease: return {};
        case GcPhase::ReconcileNamespaceCatalog: return reconcile;
        case GcPhase::CheckMountLeases: return mounts;
        case GcPhase::PlanFold: return plan;
        case GcPhase::LoadParentRuns: return parent_runs;
        case GcPhase::GroupRefObjects: return group;
        case GcPhase::LoadFoldState: return fold_state;
        case GcPhase::ReadRefChanges: return intake;
        case GcPhase::ListDeletionIntents: return intents;
        case GcPhase::ReduceBlobReferences: return reduce;
        case GcPhase::WriteFoldSeal: return seal;
        case GcPhase::WritePoolStatistics: return statistics;
        case GcPhase::DeleteScheduledBlobs: return blob_deletes;
        case GcPhase::CommitRound: return commit;
        case GcPhase::ReclaimUnusedGenerations: return reclaim;
        case GcPhase::DeleteRemovedPartManifests: return part_manifests;
        case GcPhase::DeleteOrphanManifests: return orphans;
        case GcPhase::DeleteRemovedNamespaceObjects: return namespaces;
        case GcPhase::DeleteFoldedRefObjects: return ref_objects;
        case GcPhase::ReplayOwners: return replay;
    }
    return {};
}

/// Whether `phase` publishes `key`. `system.cas_gc_log` and `system.cas_gc` show only such keys.
inline bool isPublishedPhaseKey(GcPhase phase, std::string_view key)
{
    for (const char * published : gcPublishedPhaseKeys(phase))
        if (key == published)
            return true;
    return false;
}

/// What `system.cas_gc_log` and `system.cas_gc` show of the keys a phase recorded: its published keys, and
/// `orphan_manifests_retained` as the sum of the `retained_*` keys.
inline std::map<String, UInt64> publishedPhaseMetrics(GcPhase phase, const std::map<String, UInt64> & recorded)
{
    std::map<String, UInt64> published;
    for (const auto & [key, value] : recorded)
        if (isPublishedPhaseKey(phase, key))
            published.emplace(key, value);
    if (phase == GcPhase::DeleteOrphanManifests)
    {
        using namespace GcKey;
        std::optional<UInt64> retained;
        for (const char * key : {retained_no_coverage, retained_hold, retained_unconsumed_seal, retained_tail_removal,
                                 retained_work_budget})
            if (const auto it = recorded.find(key); it != recorded.end())
                retained = retained.value_or(0) + it->second;
        if (retained)
            published.emplace(orphan_manifests_retained, *retained);
    }
    return published;
}

}
