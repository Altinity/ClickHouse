#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInstrumentedBackend.h>
#include <base/defines.h>

#include <optional>

namespace DB::Cas
{

namespace
{

/// Runs the delegated call; one that throws is counted as `Error` and its exception passes on unchanged.
template <typename Call>
auto countingErrors(CasObject object, CasRequest request, Call && call)
{
    try
    {
        return call();
    }
    catch (...)
    {
        countCasRequest(object, request, CasRequestOutcome::Error);
        throw;
    }
}

CasRequestOutcome outcomeOf(Backend::RawRemoval removal)
{
    switch (removal)
    {
        case Backend::RawRemoval::Removed:
        case Backend::RawRemoval::DeleteMarker:
            return CasRequestOutcome::Ok;
        case Backend::RawRemoval::Gone:
            return CasRequestOutcome::Miss;
        case Backend::RawRemoval::Mismatch:
            return CasRequestOutcome::Conflict;
    }
    UNREACHABLE();
}

}

InstrumentedBackend::InstrumentedBackend(BackendPtr inner_, String pool_prefix_)
    : inner(std::move(inner_))
    , pool_prefix(std::move(pool_prefix_))
{
    initCasRequestMetrics();
}

std::optional<Backend::Raw> InstrumentedBackend::read(const String & key, TransportAccess & access)
{
    const CasObject object = classifyCasObject(key, pool_prefix);
    auto result = countingErrors(object, CasRequest::Get, [&] { return inner->read(key, access); });
    countCasRequest(object, CasRequest::Get, result ? CasRequestOutcome::Ok : CasRequestOutcome::Miss);
    return result;
}

std::optional<Backend::RawMeta> InstrumentedBackend::head(const String & key, TransportAccess & access)
{
    const CasObject object = classifyCasObject(key, pool_prefix);
    auto result = countingErrors(object, CasRequest::Head, [&] { return inner->head(key, access); });
    countCasRequest(object, CasRequest::Head, result ? CasRequestOutcome::Ok : CasRequestOutcome::Miss);
    return result;
}

Backend::RawListPage InstrumentedBackend::list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access)
{
    const CasObject object = classifyCasObject(prefix, pool_prefix);
    auto page = countingErrors(object, CasRequest::List, [&] { return inner->list(prefix, cursor, limit, access); });
    countCasRequest(object, CasRequest::List, CasRequestOutcome::Ok);
    return page;
}

Backend::RawRemoval InstrumentedBackend::remove(const String & key, const String & expected_value, TransportAccess & access)
{
    const CasObject object = classifyCasObject(key, pool_prefix);
    const RawRemoval removal = countingErrors(object, CasRequest::Delete, [&] { return inner->remove(key, expected_value, access); });
    countCasRequest(object, CasRequest::Delete, outcomeOf(removal));
    return removal;
}

std::expected<String, Backend::RawConflict> InstrumentedBackend::write(
    const String & key, const String & bytes, const std::optional<String> & expected_value, TransportAccess & access)
{
    const CasObject object = classifyCasObject(key, pool_prefix);
    const CasRequest request = expected_value ? CasRequest::CompareAndSwap : CasRequest::Put;
    auto result = countingErrors(object, request, [&] { return inner->write(key, bytes, expected_value, access); });
    const CasRequestOutcome refused = expected_value ? CasRequestOutcome::Conflict : CasRequestOutcome::Exists;
    countCasRequest(object, request, result ? CasRequestOutcome::Ok : refused);
    return result;
}

std::unique_ptr<ReadBuffer> InstrumentedBackend::stream(const String & key, TransportAccess & access)
{
    const CasObject object = classifyCasObject(key, pool_prefix);
    auto result = countingErrors(object, CasRequest::Get, [&] { return inner->stream(key, access); });
    countCasRequest(object, CasRequest::Get, result ? CasRequestOutcome::Ok : CasRequestOutcome::Miss);
    return result;
}

void InstrumentedBackend::publish(const BlobPublishRequest & request, TransportAccess & access)
{
    const CasObject object = classifyCasObject(request.destination_key, pool_prefix);
    countingErrors(object, CasRequest::Put, [&] { inner->publish(request, access); });
    countCasRequest(object, CasRequest::Put, CasRequestOutcome::Ok);
}

void InstrumentedBackend::removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access)
{
    /// One request of keys of several kinds has no single object.
    CasObject object = keys.empty() ? CasObject::Other : classifyCasObject(keys.front().str(), pool_prefix);
    for (const WriteOnceKey & key : keys)
        if (classifyCasObject(key.str(), pool_prefix) != object)
            object = CasObject::Other;
    countingErrors(object, CasRequest::DeleteBatch, [&] { inner->removeManyWriteOnce(keys, access); });
    countCasRequest(object, CasRequest::DeleteBatch, CasRequestOutcome::Ok);
}

std::vector<Backend::RawBatchRemoveResult> InstrumentedBackend::removeManyIfTokensMatch(
    const std::vector<RawConditionalRemove> & removals, TransportAccess & access)
{
    return inner->removeManyIfTokensMatch(removals, access);
}

}
