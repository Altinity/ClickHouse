#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestMetrics.h>

namespace DB::Cas
{

/// Transparent `Backend` decorator that records operation counts without changing the wrapped
/// backend's results, exceptions, or state transitions. The inner backend is owned by this object.
///
/// Each call of a primitive counts one cell of `cas_requests_total` (`CasRequestMetrics.h`), a call that throws
/// included: its exception is counted as `error` and rethrown unchanged. The pool wraps its backend once in
/// `Pool::open`, so background writers and GC are counted with foreground calls.
class InstrumentedBackend final : public Backend
{
public:
    /// Registers `cas_requests_total` before any call, so counting a call never allocates.
    InstrumentedBackend(BackendPtr inner_, String pool_prefix_);

    /// Capability checks are deliberately uninstrumented: they do not represent storage operations.
    void checkPoolPreconditions() override { inner->checkPoolPreconditions(); }
    void checkSkipAccessCheckSupport() override { inner->checkSkipAccessCheckSupport(); }
    void checkConditionalWriteSingleAttemptSupport() override { inner->checkConditionalWriteSingleAttemptSupport(); }

    /// The typed sentinel probe is a diagnostic/authoritative read, not a routine storage operation —
    /// deliberately uninstrumented, like the capability checks above.
    SentinelProbeResult probeSentinelRaw(const String & key, TransportAccess & access) override
    {
        return inner->probeSentinelRaw(key, access);
    }

    std::optional<Raw> read(const String & key, TransportAccess & access) override;
    std::optional<RawMeta> head(const String & key, TransportAccess & access) override;
    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override;
    RawRemoval remove(const String & key, const String & expected_value, TransportAccess & access) override;

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override;
    std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(
        const std::vector<RawConditionalRemove> & removals, TransportAccess & access) override;

    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value, TransportAccess & access) override;

    std::unique_ptr<ReadBuffer> stream(const String & key, TransportAccess & access) override;

    void publish(const BlobPublishRequest & request, TransportAccess & access) override;

    /// These are properties of the wrapped backend, not operations to count.
    Dialect dialect() const override { return inner->dialect(); }
    bool supportsListTokens() const override { return inner->supportsListTokens(); }
    uint64_t attemptTimeoutMs() const override { return inner->attemptTimeoutMs(); }
    uint64_t attemptEnvelopeMs() const override { return inner->attemptEnvelopeMs(); }
    size_t bulkDeleteKeyLimit() const override { return inner->bulkDeleteKeyLimit(); }
    size_t conditionalBatchDeleteKeyLimit() const override { return inner->conditionalBatchDeleteKeyLimit(); }
    void pinConditionalBatchDeleteSupport(const bool supported) override { inner->pinConditionalBatchDeleteSupport(supported); }
    bool refreshCredentials() override { return inner->refreshCredentials(); }

private:
    BackendPtr inner;
    const String pool_prefix;
};

}
