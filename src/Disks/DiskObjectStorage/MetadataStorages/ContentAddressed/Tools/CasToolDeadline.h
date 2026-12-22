#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Common/Exception.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <limits>
#include <string>
#include <string_view>

namespace DB::ErrorCodes
{
    extern const int NETWORK_ERROR;
    extern const int TIMEOUT_EXCEEDED;
}

namespace DB::Cas
{

/// The deadline of one `cas-fsck` or `SYSTEM CAS FSCK` run, fixed once on the clock of the request plane
/// the tool sends through. The tool's checks and the engine's refusal of a late request read that one clock, so running
/// out of time is the tool's `TIMEOUT_EXCEEDED`, never a failed request. Default-constructed: no deadline.
/// It can also carry an interruption check that every `check` and `bound` runs first, so a caller that has no deadline
/// can still stop the scan at the same points. Safe to read from several threads if the interruption check is.
class ToolDeadline
{
public:
    ToolDeadline() = default;

    /// `timeout` from now on the clock of `requests`, which must outlive this object. `advice` ends the timeout message
    /// and tells the operator what to do next.
    ToolDeadline(const CasRequests & requests_, std::chrono::milliseconds timeout, std::string tool_, std::string advice_)
        : requests(&requests_)
        , deadline_ms(saturatingAdd(requests_.nowMs(), static_cast<uint64_t>(std::max<int64_t>(timeout.count(), 0))))
        , tool(std::move(tool_))
        , advice(std::move(advice_))
    {
    }

    /// A copy whose `check` and `bound` call `interrupt` first; it throws to stop the scan.
    ToolDeadline withInterrupt(std::function<void()> interrupt_) const
    {
        ToolDeadline copy = *this;
        copy.interrupt = std::move(interrupt_);
        return copy;
    }

    bool passed() const { return requests && requests->nowMs() >= deadline_ms; }

    /// Milliseconds left; 0 once passed. Without a deadline, the largest value.
    uint64_t remainingMs() const
    {
        if (!requests)
            return std::numeric_limits<uint64_t>::max();
        const uint64_t now = requests->nowMs();
        return now >= deadline_ms ? 0 : deadline_ms - now;
    }

    [[noreturn]] void throwExceeded(std::string_view phase) const
    {
        throw Exception(ErrorCodes::TIMEOUT_EXCEEDED, "{}: exceeded the deadline during '{}' — {}.", tool, phase, advice);
    }

    /// Whether `withInterrupt` installed a check.
    bool interruptible() const { return static_cast<bool>(interrupt); }

    /// Runs the interruption check only, without the deadline: for a caller that is not at a scan point, such as the
    /// request engine at a retry pause.
    void throwIfInterrupted() const
    {
        if (interrupt)
            interrupt();
    }

    /// Runs the interruption check, then throws `TIMEOUT_EXCEEDED` naming `phase` once the deadline has passed.
    void check(std::string_view phase) const
    {
        throwIfInterrupted();
        if (passed())
            throwExceeded(phase);
    }

    /// The policy of one request: the standard budget, ending no later than the deadline. Throws the timeout when one
    /// attempt no longer fits, as the engine would refuse it with a retry-later error a tolerant caller counts as a finding.
    Retry bound(const CasOperation & op, std::string_view phase) const
    {
        check(phase);
        if (!requests)
            return Retry::standard();
        const Retry chosen = Retry::standard().cappedAt(deadline_ms);
        if (!op.oneAttemptFits(chosen))
            throwExceeded(phase);
        return chosen;
    }

    /// For a caller that tolerates a failed request: throws the timeout when `failure` is the engine's retry-later
    /// give-up and no attempt fits before the deadline any more. The engine refuses an attempt that does not fit and the
    /// clock only moves forward, so a request given up for lack of time is the timeout, not the caller's finding.
    void rethrowIfOutOfTime(const CasOperation & op, const Exception & failure, std::string_view phase) const
    {
        if (requests && failure.code() == ErrorCodes::NETWORK_ERROR && !op.oneAttemptFitsBefore(deadline_ms))
            throwExceeded(phase);
    }

private:
    static uint64_t saturatingAdd(uint64_t a, uint64_t b)
    {
        return a > std::numeric_limits<uint64_t>::max() - b ? std::numeric_limits<uint64_t>::max() : a + b;
    }

    const CasRequests * requests = nullptr;
    uint64_t deadline_ms = 0;
    std::string tool;
    std::string advice;
    std::function<void()> interrupt;
};

}
