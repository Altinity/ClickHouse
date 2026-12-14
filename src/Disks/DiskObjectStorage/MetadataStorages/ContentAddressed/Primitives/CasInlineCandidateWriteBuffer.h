#pragma once

#include <IO/WriteBufferFromFileBase.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string_view>

namespace DB::Cas
{

/// Shared by the inline-candidate writers of one disk transaction and by their finalized payloads.
/// Charges the requested capacity of payload arrays, including both arrays during a reallocation.
class InlineWriteMemoryBudget
{
public:
    explicit InlineWriteMemoryBudget(size_t limit_) : limit(limit_) {}
    size_t reservedBytes() const noexcept { return reserved.load(std::memory_order_relaxed); }

private:
    friend class InlineCandidatePayload;

    bool tryReserve(size_t size) noexcept;
    void release(size_t size) noexcept { reserved.fetch_sub(size, std::memory_order_relaxed); }

    const size_t limit;
    std::atomic<size_t> reserved{0};
};

/// After finalize, hardlinks and in-flight readers share the same allocation and reservation.
class InlineCandidatePayload
{
public:
    explicit InlineCandidatePayload(std::shared_ptr<InlineWriteMemoryBudget> budget_) : budget(std::move(budget_)) {}
    ~InlineCandidatePayload();

    std::string_view view() const noexcept { return length ? std::string_view(buffer.get(), length) : std::string_view{""}; }

private:
    friend class InlineCandidateWriteBuffer;

    bool trySetCapacity(size_t new_capacity);
    void tryShrinkToFit();

    const std::shared_ptr<InlineWriteMemoryBudget> budget;
    std::unique_ptr<char[]> buffer;
    size_t length = 0;
    size_t capacity = 0;
};

using InlineCandidatePayloadPtr = std::shared_ptr<const InlineCandidatePayload>;

class InlineCandidateWriteBuffer final : public WriteBufferFromFileBase
{
public:
    using CreateLocalStagingWriter = std::function<std::unique_ptr<WriteBuffer>()>;
    using OnInMemoryPayloadFinalized = std::function<void(InlineCandidatePayloadPtr)>;

    InlineCandidateWriteBuffer(
        String path_, size_t buf_size, size_t max_inline_bytes_, std::shared_ptr<InlineWriteMemoryBudget> budget,
        CreateLocalStagingWriter create_local_staging_writer_, OnInMemoryPayloadFinalized on_in_memory_payload_finalized_);
    ~InlineCandidateWriteBuffer() override;

    String getFileName() const override { return path; }
    void preFinalize() override;
    void sync() override;

private:
    void nextImpl() override;
    void finalizeImpl() override;
    void cancelImpl() noexcept override;

    const String path;
    const size_t transfer_size;
    const size_t max_inline_bytes;
    const CreateLocalStagingWriter create_local_staging_writer;
    const OnInMemoryPayloadFinalized on_in_memory_payload_finalized;

    std::shared_ptr<InlineCandidatePayload> in_memory_payload;
    std::unique_ptr<WriteBuffer> local_staging_writer;
    /// Hold the first byte beyond the current allocation so that growth or spill waits for more input.
    /// Flushing a file of exactly 1 MiB can then leave its payload in memory.
    char overflow_byte = 0;
    bool finishing = false;
};

}
