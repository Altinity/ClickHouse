#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestMetrics.h>
#include <Common/DimensionalMetrics.h>
#include <Common/Exception.h>
#include <base/defines.h>

#include <array>
#include <atomic>

namespace DB::Cas
{

namespace
{

constexpr std::array<std::string_view, 7> object_labels{"blob", "manifest", "ref", "intent", "server_root", "gc_state", "other"};
constexpr std::array<std::string_view, 7> request_labels{"put", "compare_and_swap", "head", "get", "delete", "delete_batch", "list"};
constexpr std::array<std::string_view, 5> outcome_labels{"ok", "exists", "conflict", "miss", "error"};

constexpr size_t cellIndex(size_t object, size_t request, size_t outcome)
{
    return (object * request_labels.size() + request) * outcome_labels.size() + outcome;
}

bool canOccur(CasRequest request, CasRequestOutcome outcome)
{
    switch (outcome)
    {
        case CasRequestOutcome::Ok:
        case CasRequestOutcome::Error:
            return true;
        case CasRequestOutcome::Exists:
            return request == CasRequest::Put;
        case CasRequestOutcome::Conflict:
            return request == CasRequest::CompareAndSwap || request == CasRequest::Delete;
        case CasRequestOutcome::Miss:
            return request == CasRequest::Head || request == CasRequest::Get || request == CasRequest::Delete;
    }
    return false;
}

/// Cells are created at their first count, so the table holds only cells that have counted.
struct Registry
{
    DimensionalMetrics::MetricFamily & family;
    std::array<std::atomic<DimensionalMetrics::Metric *>, object_labels.size() * request_labels.size() * outcome_labels.size()> cells{};
};

/// One registration per process: `Factory::registerMetric` adds a second family of the same name if called twice.
Registry & registry()
{
    static Registry instance{DimensionalMetrics::Factory::instance().registerMetric(
        "cas_requests_total",
        "Number of calls content-addressed storage (CAS) made to its object store, by object (blob, manifest, ref, "
        "intent, server_root, gc_state, other), request (put, compare_and_swap, head, get, delete, delete_batch, list) "
        "and outcome (ok, exists, conflict, miss, error: the call failed). A call is one storage operation, not one "
        "HTTP request: retries inside the storage client are not seen. Reads of part data, staging uploads, reads "
        "and cleanup, capability checks and sentinel reads are not counted. The requests of a mount's capability probe "
        "are counted, under objects other and intent. Throttling is counted in S3ReadRequestsThrottling and "
        "S3WriteRequestsThrottling. A conditional batch delete of blobs (DeleteObjects with per-key ETags) counts as one "
        "delete_batch request; DiskS3ConditionalDeleteObjects counts the S3 disk's attempts separately.",
        {"object", "request", "outcome"},
        {},
        DimensionalMetrics::MetricType::Counter)};
    return instance;
}

size_t cellIndex(CasObject object, CasRequest request, CasRequestOutcome outcome)
{
    return cellIndex(static_cast<size_t>(object), static_cast<size_t>(request), static_cast<size_t>(outcome));
}

}

CasObject classifyCasObject(const String & key, std::string_view pool_prefix)
{
    std::string_view rest = key;
    if (!rest.starts_with(pool_prefix) || !rest.substr(pool_prefix.size()).starts_with('/'))
        return CasObject::Other;
    rest.remove_prefix(pool_prefix.size() + 1);
    const auto component = [&rest]
    {
        const std::string_view first = rest.substr(0, rest.find('/'));
        rest.remove_prefix(std::min(rest.size(), first.size() + 1));
        return first;
    };
    const std::string_view first = component();
    if (first == "blobs")
        return CasObject::Blob;
    if (first == "blob-intents")
        return CasObject::Intent;
    if (first == "roots")
        return CasObject::Ref;
    if (first == "gc")
        return component() == "server-roots" ? CasObject::ServerRoot : CasObject::GcState;
    if (first == "cas")
    {
        const std::string_view second = component();
        if (second == "manifests")
            return CasObject::Manifest;
        if (second == "ns")
            return CasObject::Ref;
    }
    return CasObject::Other;
}

void initCasRequestMetrics()
{
    registry();
}

void countCasRequest(CasObject object, CasRequest request, CasRequestOutcome outcome) noexcept
{
    chassert(canOccur(request, outcome));
    if (!canOccur(request, outcome))
        return;
    /// Instrumentation only: a failure to create the cell must not replace the request's own result.
    try
    {
        Registry & r = registry();
        std::atomic<DimensionalMetrics::Metric *> & slot = r.cells[cellIndex(object, request, outcome)];
        DimensionalMetrics::Metric * metric = slot.load(std::memory_order_acquire);
        if (!metric)
        {
            metric = &r.family.withLabels(
                {String(object_labels[static_cast<size_t>(object)]),
                 String(request_labels[static_cast<size_t>(request)]),
                 String(outcome_labels[static_cast<size_t>(outcome)])});
            slot.store(metric, std::memory_order_release);
        }
        metric->increment();
    }
    catch (...)
    {
        /// The logger lookup can throw too.
        try
        {
            tryLogCurrentException("CasRequestMetrics");
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
    }
}

double casRequestCount(CasObject object, CasRequest request, CasRequestOutcome outcome)
{
    const DimensionalMetrics::Metric * metric = registry().cells[cellIndex(object, request, outcome)].load(std::memory_order_acquire);
    return metric ? metric->get() : 0;
}

}
