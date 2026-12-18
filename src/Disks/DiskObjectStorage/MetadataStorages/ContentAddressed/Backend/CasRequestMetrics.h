#pragma once
#include <base/types.h>
#include <string_view>

namespace DB::Cas
{

/// The `cas_requests_total` counter family of `system.dimensional_metrics`: calls of the CAS backend primitives by
/// object, request and outcome. A call is not an HTTP request: one call can issue none or several.

/// The `object` label: what a key names, by the path components after the pool prefix, first match:
///   blobs/ (legacy `.meta` siblings included)              -> Blob
///   cas/manifests/                                          -> Manifest
///   cas/ns/ (stream/, state/, a listing of the prefix), roots/ -> Ref
///   blob-intents/ (its `_probe/` subtree included)          -> Intent
///   gc/server-roots/                                        -> ServerRoot
///   gc/ (state, heartbeat, maintenance cursor, generations) -> GcState
///   anything else (cas/ref_catalog, _pool_meta, _probe/, staging/, a key outside the prefix) -> Other
enum class CasObject : uint8_t
{
    Blob,
    Manifest,
    Ref,
    Intent,
    ServerRoot,
    GcState,
    Other,
};

/// The `request` label, by backend primitive: `write` without an expected value and `publish` -> Put; `write` with
/// one -> CompareAndSwap; `head` -> Head; `read` and `stream` -> Get; `remove` -> Delete; `removeManyWriteOnce`
/// -> DeleteBatch; `list` -> List.
enum class CasRequest : uint8_t
{
    Put,
    CompareAndSwap,
    Head,
    Get,
    Delete,
    DeleteBatch,
    List,
};

/// The `outcome` label. Exists: a create found the key present. Conflict: a replace or a conditional delete found
/// another incarnation. Miss: no object. Error: the call threw.
enum class CasRequestOutcome : uint8_t
{
    Ok,
    Exists,
    Conflict,
    Miss,
    Error,
};

CasObject classifyCasObject(const String & key, std::string_view pool_prefix);

/// Registers the family, once per process; later calls do nothing. Cells are created at their first count.
void initCasRequestMetrics();

/// Never throws: a failure to create the cell is logged and the count is lost. A (request, outcome) pair that
/// cannot occur is not counted and trips `chassert`.
void countCasRequest(CasObject object, CasRequest request, CasRequestOutcome outcome) noexcept;

/// The value of one cell; 0 for a cell that has not counted. Does not create the cell.
double casRequestCount(CasObject object, CasRequest request, CasRequestOutcome outcome);

}
