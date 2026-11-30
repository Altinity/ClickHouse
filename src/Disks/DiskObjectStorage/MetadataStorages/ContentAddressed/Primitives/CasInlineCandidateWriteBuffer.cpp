#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasInlineCandidateWriteBuffer.h>

#include <Common/ProfileEvents.h>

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

InlineCandidateWriteBuffer::InlineCandidateWriteBuffer(
    String path_, size_t buf_size, size_t max_inline_bytes_, std::shared_ptr<InlineWriteMemoryBudget> budget,
    CreateLocalWriter create_local_writer_, OnInline on_inline_)
    : WriteBufferFromFileBase(0, nullptr, 0)
    , path(std::move(path_))
    , transfer_size(std::clamp<size_t>(buf_size, 1, 65536))
    , max_inline_bytes(max_inline_bytes_)
    , create_local_writer(std::move(create_local_writer_))
    , on_inline(std::move(on_inline_))
    , payload(std::make_shared<InlineCandidatePayload>(std::move(budget)))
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
    if (local)
    {
        local->write(working_buffer.begin(), offset());
        return;
    }

    if (working_buffer.begin() == &overflow_byte)
    {
        const size_t needed = payload->length + 1;
        const size_t target = finishing ? needed
            : std::min(max_inline_bytes, payload->capacity ? 2 * payload->capacity : std::min<size_t>(transfer_size, 4096));
        if (needed > max_inline_bytes || !payload->trySetCapacity(std::max(needed, target)))
        {
            local = create_local_writer();
            const auto prefix = payload->view();
            if (!prefix.empty())
                local->write(prefix.data(), prefix.size());
            local->write(overflow_byte);
            payload.reset();
            resize(transfer_size);
            if (needed <= max_inline_bytes)
                ProfileEvents::increment(ProfileEvents::CASInlineWriteMemoryBudgetSpills);
            return;
        }
        payload->buffer[payload->length++] = overflow_byte;
    }
    else
    {
        payload->length += offset();
    }

    if (payload->length == payload->capacity)
        set(&overflow_byte, 1);
    else
        set(payload->buffer.get() + payload->length, payload->capacity - payload->length);
}

void InlineCandidateWriteBuffer::preFinalize()
{
    finishing = true;
    next();
    if (local)
        local->preFinalize();
}

void InlineCandidateWriteBuffer::finalizeImpl()
{
    finishing = true;
    next();
    if (local)
    {
        local->finalize();
        return;
    }

    set(&overflow_byte, 1);
    /// Keep the current allocation if the budget cannot also accommodate a compact copy.
    payload->trySetCapacity(payload->length);
    on_inline(std::move(payload));
}

void InlineCandidateWriteBuffer::cancelImpl() noexcept
{
    set(&overflow_byte, 1);
    payload.reset();
    if (local)
        local->cancel();
}

void InlineCandidateWriteBuffer::sync()
{
    next();
    if (local)
        local->sync();
}

}
