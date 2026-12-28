#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasInlineCandidateWriteBuffer.h>

#include <Common/ProfileEvents.h>
#include <base/unit.h>

#include <algorithm>
#include <cstring>

namespace ProfileEvents
{
    extern const Event CASInlineWriteMemoryBudgetSpills;
}

namespace DB::Cas
{

bool InlineWriteMemoryBudget::tryReserve(size_t size) noexcept
{
    size_t current = reservedBytes();
    for (;;)
    {
        chassert(current <= limit);
        if (size > limit - current)
            return false;
        if (reserved.compare_exchange_weak(current, current + size, std::memory_order_relaxed))
            return true;
    }
}

InlineCandidatePayload::~InlineCandidatePayload()
{
    buffer.reset();
    budget->release(capacity);
}

bool InlineCandidatePayload::trySetCapacity(size_t new_capacity)
{
    if (new_capacity == capacity)
        return true;
    if (!budget->tryReserve(new_capacity))
        return false;

    std::unique_ptr<char[]> replacement;
    try
    {
        replacement = std::make_unique_for_overwrite<char[]>(new_capacity);
    }
    catch (...)
    {
        budget->release(new_capacity);
        throw;
    }

    if (length)
        std::memcpy(replacement.get(), buffer.get(), length);

    buffer = std::move(replacement);
    budget->release(capacity);
    capacity = new_capacity;

    return true;
}

void InlineCandidatePayload::tryShrinkToFit()
{
    constexpr size_t min_bytes_to_reclaim = 1_KiB;
    constexpr size_t max_bytes_to_copy_per_byte_reclaimed = 3;

    /// Skip the extra allocation for small savings. A 3:1 copy limit requires at least 25% unused capacity.
    /// Keep the current allocation if the budget cannot also accommodate the compact copy.
    const size_t unused_capacity = capacity - length;
    if (unused_capacity >= min_bytes_to_reclaim && length <= max_bytes_to_copy_per_byte_reclaimed * unused_capacity)
        trySetCapacity(length);
}

InlineCandidateWriteBuffer::InlineCandidateWriteBuffer(
    String path_, size_t buf_size, size_t max_inline_bytes_, std::shared_ptr<InlineWriteMemoryBudget> budget,
    CreateLocalStagingWriter create_local_staging_writer_, OnInMemoryPayloadFinalized on_in_memory_payload_finalized_)
    : WriteBufferFromFileBase(0, nullptr, 0)
    , path(std::move(path_))
    , transfer_size(std::clamp<size_t>(buf_size, 1, 65536))
    , max_inline_bytes(max_inline_bytes_)
    , create_local_staging_writer(std::move(create_local_staging_writer_))
    , on_in_memory_payload_finalized(std::move(on_in_memory_payload_finalized_))
    , in_memory_payload(std::make_shared<InlineCandidatePayload>(std::move(budget)))
{
    /// The caller can write directly into a payload array, so there is no separate uncharged inline I/O buffer.
    padded = false;
    set(&overflow_byte, 1);
}

InlineCandidateWriteBuffer::~InlineCandidateWriteBuffer()
{
    cancel();
}

void InlineCandidateWriteBuffer::nextImpl()
{
    if (local_staging_writer)
    {
        local_staging_writer->write(working_buffer.begin(), offset());
        return;
    }

    /// `length` excludes the bytes pending in this flush. When it already equals `capacity`
    /// (including zero at construction), the active write range is `overflow_byte`.
    /// `WriteBuffer::next` skips empty flushes, so that byte has been written.
    if (in_memory_payload->length == in_memory_payload->capacity)
    {
        const size_t needed = in_memory_payload->length + 1;
        const size_t target = finishing ? needed
            : std::min(max_inline_bytes, in_memory_payload->capacity ? 2 * in_memory_payload->capacity : std::min<size_t>(transfer_size, 4096));

        if (needed > max_inline_bytes || !in_memory_payload->trySetCapacity(std::max(needed, target)))
        {
            local_staging_writer = create_local_staging_writer();
            const auto prefix = in_memory_payload->view();
            if (!prefix.empty())
                local_staging_writer->write(prefix.data(), prefix.size());
            local_staging_writer->write(overflow_byte);
            in_memory_payload.reset();
            resize(transfer_size);
            if (needed <= max_inline_bytes)
                ProfileEvents::increment(ProfileEvents::CASInlineWriteMemoryBudgetSpills);
            return;
        }
        in_memory_payload->buffer[in_memory_payload->length++] = overflow_byte;
    }
    else
    {
        in_memory_payload->length += offset();
    }

    if (in_memory_payload->length == in_memory_payload->capacity)
        set(&overflow_byte, 1);
    else
        set(in_memory_payload->buffer.get() + in_memory_payload->length, in_memory_payload->capacity - in_memory_payload->length);
}

void InlineCandidateWriteBuffer::preFinalize()
{
    finishing = true;
    next();
    if (local_staging_writer)
        local_staging_writer->preFinalize();
}

void InlineCandidateWriteBuffer::finalizeImpl()
{
    finishing = true;
    next();
    if (local_staging_writer)
    {
        local_staging_writer->finalize();
        return;
    }

    set(&overflow_byte, 1);
    in_memory_payload->tryShrinkToFit();
    on_in_memory_payload_finalized(std::move(in_memory_payload));
}

void InlineCandidateWriteBuffer::cancelImpl() noexcept
{
    set(&overflow_byte, 1);
    in_memory_payload.reset();
    if (local_staging_writer)
        local_staging_writer->cancel();
}

void InlineCandidateWriteBuffer::sync()
{
    next();
    if (local_staging_writer)
        local_staging_writer->sync();
}

}
