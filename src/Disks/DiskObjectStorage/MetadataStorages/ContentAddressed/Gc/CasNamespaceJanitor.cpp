#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasNamespaceJanitor.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcMaintenanceState.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Common/Exception.h>
#include <fmt/format.h>
#include <algorithm>

namespace DB::Cas
{

namespace
{

/// The legacy `casPut` this write replaces reported a definite conflict as a value (never a failure to
/// this caller) and reported a store failure -- a refusal, an exhausted policy -- by throwing. Only
/// `Refused`/`GaveUp` are the alternatives a thrown exception used to carry, so only those propagate;
/// `Committed`/`Declined`/`Conflict` stay silent exactly as they did before.
void throwOnRefusedOrGaveUp(WriteResult && result, std::string_view what)
{
    if (std::holds_alternative<Refused>(result) || std::holds_alternative<GaveUp>(result))
        (void)orThrow(std::move(result), what);
}

void removeOnCallerThread(CasOperation & op, const std::vector<WriteOnceKey> & keys, NamespaceJanitorResult & out)
{
    for (size_t begin = 0; begin < keys.size(); begin += kBulkDeleteMaxKeys)
    {
        const std::vector<WriteOnceKey> batch(
            keys.begin() + begin, keys.begin() + std::min(keys.size(), begin + kBulkDeleteMaxKeys));
        ++out.delete_requests;
        try
        {
            op.removeManyWriteOnce(batch, Retry::standard());
            out.deleted += batch.size();
        }
        catch (const std::exception & e)
        {
            out.leaked += batch.size();
            out.anomalies.push_back(fmt::format(
                "leaked {} dead-life objects starting at '{}': batch delete failed: {}",
                batch.size(), batch.front().str(), e.what()));
        }
    }
}

}

NamespaceJanitor::NamespaceJanitor(
    CasRequests & requests_, const Layout & layout_, size_t page_budget_, RemoveWriteOnce remove_write_once_keys_)
    : requests(requests_)
    , layout(layout_)
    , page_budget(page_budget_)
    , remove_write_once_keys(remove_write_once_keys_ ? std::move(remove_write_once_keys_) : removeOnCallerThread)
{
}

NamespaceJanitorResult NamespaceJanitor::runOnePage(bool suppress_deletes, Liveness liveness, bool first_page_of_pass)
{
    NamespaceJanitorResult result;
    CasOperation op = requests.admit(std::move(liveness));
    const GcMaintenanceReadResult progress = readGcMaintenanceState(op, layout);
    if (progress.status == GcMaintenanceReadStatus::Corrupt)
    {
        result.anomalies.push_back(progress.diagnostic);
        throwOnRefusedOrGaveUp(
            casGcMaintenanceState(op, layout, progress.etag, GcMaintenanceState{}, Retry::standard()),
            "CAS namespace janitor: corrupt maintenance-state reset");
        return result;
    }

    const String cursor = progress.state ? progress.state->janitor_cursor : String{};
    ListPage page;
    try
    {
        page = op.list(layout.namespaceRootPrefix(), cursor, page_budget, Retry::standard());
    }
    catch (...)
    {
        /// A stopped query's failed `LIST` keeps the scan's progress: the reset is optional, and the stop vetoed
        /// every further request.
        if (!first_page_of_pass || queryStopRequested())
            throw;
        const std::exception_ptr list_failure = std::current_exception();
        WriteResult reset = casGcMaintenanceState(op, layout, progress.etag, GcMaintenanceState{}, Retry::once());
        /// A reset that may still land outranks the listing error.
        if (const auto * gave_up = std::get_if<GaveUp>(&reset); gave_up && gave_up->why == GaveUp::Why::Unresolved && gave_up->sent_any)
            (void)orThrow(std::move(reset), "CAS GC janitor cursor reset after a failed LIST");
        std::rethrow_exception(list_failure);
    }
    result.pages = 1;
    result.keys = page.keys.size();

    const CasRefCatalog::Snapshot catalog_cut = CasRefCatalog::read(op, layout);
    bool ambiguous = false;
    try
    {
        catalog_cut.life_index.throwIfAmbiguous("CAS namespace janitor");
    }
    catch (const DB::Exception & e)
    {
        result.anomalies.push_back(e.message());
        ambiguous = true;
    }
    /// A valid page is complete only when the round had deletion authority for every dead-life
    /// candidate on it. Advancing while the global gate is closed can phase-lock a dead page onto
    /// every suppressed round and a different page onto every bounded forced fold. An ambiguous cut
    /// retains the old cursor so an authoritative round retries the exact page; a lost liveness sample
    /// only reaches this retained-cursor path when it is caught between the two `op.admitted()` checks
    /// below -- a sample lost earlier throws out of a read verb (the maintenance read, the list, or a
    /// HEAD) before this line is ever reached, ending the page by exception instead. Malformed keys,
    /// absent objects and token mismatches are final per-key outcomes and therefore do not by
    /// themselves prevent progress.
    bool page_decided = !ambiguous && !suppress_deletes;
    std::vector<WriteOnceKey> dead_stream_keys;
    /// A request that failed for a stopped query ends the page with that failure, unpublished.
    std::exception_ptr stopped_query_failure;

    if (ambiguous || !cursor.empty() || !page.next_cursor.empty())
        result.has_pending_work = true;

    for (const ListedKey & listed : page.keys)
    {
        std::optional<NamespaceLifePhysicalId> life_id;
        std::optional<ParsedRefObjectKey> stream_key;
        try
        {
            if (listed.key.starts_with(layout.namespaceStreamRootPrefix()))
            {
                stream_key = layout.parseRefObjectKey(listed.key);
                if (stream_key)
                    life_id = stream_key->life_id;
            }
            else if (listed.key.starts_with(layout.namespaceStateRootPrefix()))
            {
                if (const auto parsed = layout.parseRefCkptKey(listed.key))
                    life_id = *parsed;
                else if (const auto file_parsed = layout.parseNamespaceFileKey(listed.key))
                    life_id = file_parsed->life_id;
            }
        }
        catch (const DB::Exception & e)
        {
            result.anomalies.push_back(listed.key + ": " + e.message());
            continue;
        }

        if (!life_id)
        {
            result.anomalies.push_back(listed.key + ": unrecognized namespace object key");
            continue;
        }
        if (!ambiguous && !catalog_cut.life_index.resolve(*life_id))
            result.has_pending_work = true;
        if (ambiguous || suppress_deletes || catalog_cut.life_index.resolve(*life_id))
            continue;

        if (stream_key)
        {
            if (std::optional<WriteOnceKey> write_once = layout.writeOnceStreamKey(*stream_key, listed.key))
            {
                dead_stream_keys.push_back(std::move(*write_once));
                continue;
            }
        }

        std::optional<Etag> etag = listed.etag;
        if (!etag)
        {
            try
            {
                const std::optional<Meta> current = op.head(listed.key, Retry::standard());
                if (!current)
                    continue;
                etag = current->etag;
            }
            catch (const std::exception & e)
            {
                ++result.leaked;
                result.anomalies.push_back(
                    "leaked dead-life object '" + listed.key + "': exact HEAD failed: " + e.what());
                if (queryStopRequested())
                {
                    stopped_query_failure = std::current_exception();
                    break;
                }
                continue;
            }
        }
        if (!op.admitted())
        {
            page_decided = false;
            break;
        }
        ++result.delete_requests;
        try
        {
            if (op.remove(listed.key, *etag, Retry::standard()) == Removal::Removed)
                ++result.deleted;
        }
        catch (const std::exception & e)
        {
            ++result.leaked;
            result.anomalies.push_back(
                "leaked dead-life object '" + listed.key + "': exact delete failed: " + e.what());
            if (queryStopRequested())
            {
                stopped_query_failure = std::current_exception();
                break;
            }
        }
    }
    if (stopped_query_failure)
        std::rethrow_exception(stopped_query_failure);

    if (page_decided && !dead_stream_keys.empty() && op.admitted())
        remove_write_once_keys(op, dead_stream_keys, result);

    /// Recheck even when the page had no dead candidate. A tenure that observes fence loss after LIST
    /// or after the last delete must not publish progress. Loss after this check may still race
    /// with the leak-only maintenance CAS; already completed exact deletes remain safe to repeat.
    if (page_decided && !op.admitted())
        page_decided = false;

    bool published = false;
    if (page_decided)
    {
        const GcMaintenanceState next{.janitor_cursor = page.next_cursor};
        std::optional<WriteResult> outcome;
        try
        {
            outcome = casGcMaintenanceState(op, layout, progress.etag, next, Retry::standard());
        }
        catch (const std::exception & e)
        {
            if (queryStopRequested())
                throw;
            result.anomalies.push_back("cursor publication failed: " + String(e.what()));
        }
        /// A stopped query's caller must learn that the cursor write may still land, or that the store refused it.
        const auto * gave_up = outcome ? std::get_if<GaveUp>(&*outcome) : nullptr;
        const bool unresolved = gave_up && gave_up->why == GaveUp::Why::Unresolved && gave_up->sent_any;
        const bool refused = outcome && std::holds_alternative<Refused>(*outcome);
        if ((unresolved || refused) && queryStopRequested())
            (void)orThrow(std::move(*outcome), "CAS GC janitor cursor publication");
        if (outcome && (std::holds_alternative<Refused>(*outcome) || std::holds_alternative<GaveUp>(*outcome)))
            result.anomalies.push_back("cursor publication did not commit");
        else if (outcome && std::holds_alternative<Committed>(*outcome))
        {
            published = true;
            result.more = result.deleted > 0 && !(cursor.empty() && page.next_cursor.empty());
        }
    }
    /// An unpublished page is listed again, so its failed keys are not leaked yet.
    if (!published)
        result.leaked = 0;
    if (result.leaked > 0 || !result.anomalies.empty() || result.deleted > 0)
        result.has_pending_work = true;
    return result;
}

}
