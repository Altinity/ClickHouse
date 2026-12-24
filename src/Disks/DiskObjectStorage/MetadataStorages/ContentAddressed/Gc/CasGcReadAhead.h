#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasWriteResult.h>
#include <Common/ThreadPool.h>
#include <base/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace DB::Cas
{

/// The source a tagged read belongs to, for the fold's per-family accounting. `Other` is never counted.
enum class ReadFamily : uint8_t
{
    RefCheckpoint,
    RefLog,
    Manifest,
    /// The `HEAD` before the body delete of a pending row.
    PendingHead,
    /// The `HEAD` of a row whose blob gained a reference in this round.
    SpareHead,
    Other,
};

/// Owner-thread counts and elapsed time of one family's reads; see `GcReadAhead::enableFamilyAccounting`.
struct ReadFamilyStats
{
    UInt64 issued = 0;
    UInt64 takes = 0;
    UInt64 awaited = 0;
    UInt64 unhinted = 0;
    UInt64 wait_ns = 0;
    UInt64 apply_ns = 0;

    bool operator==(const ReadFamilyStats &) const = default;
};

/// `std::chrono::steady_clock` in nanoseconds; noexcept, unlike `clock_gettime_ns`.
UInt64 steadyNowNs() noexcept;

/// Read-ahead and jobs in front of ONE admitted operation. A caller HINTS keys the sequential code will read
/// next; workers fetch them on `pool`, each through an operation resumed under the SAME admitted
/// generation as the caller's (no liveness -- exactly the fold's own admission); a TAKE returns the
/// fetched result, rethrows the worker's exception, or -- for a key nobody hinted -- performs the
/// request inline. A hinted read is taken at the site and in the
/// order of the inline read; only WHEN the bytes were fetched moves. At concurrency 1 nothing is ever hinted.
///
/// A JOB (`startJob`) is the fold's own request, not read-ahead: never speculative. Jobs, and the adoption `HEAD`
/// they defer, are answered in send order.
///
/// Why a result may be fetched early: the objects the fold reads are write-once (a present body is
/// the same body later), a ref log read absent early is still a key read absent during this round,
/// which is all the fold's cut asks of it, and a manifest body still being uploaded when the early
/// read lands yields the same hold a slightly earlier sequential read yields.
///
/// Only the result TAKEN, in the walk's order, decides anything; a hint never does. So a hint can cost
/// a wasted read, never change a verdict. The walk's ref-log hints are the ids above the key the walk reads
/// next, in its epoch, up to the greatest key planning read present there. At most the window of them are
/// in flight, within the walk's read budget, and bodies planning kept are skipped. `walkRefChain`, through `ReadAheadKeyReader`, hints inside the
/// current epoch, up to a generation 1 or 2 `committed_through` when it has one. A hinted key the walk
/// never takes -- past a tombstone, past the chain's end, or after a hold -- is discarded.
///
/// Memory is the CALLER's to bound: `pending` counts hinted-but-untaken slots and `window` is how
/// many a hinting site keeps in flight. A key hinted twice is one request. Results never taken are
/// awaited by the destructor, or discarded explicitly by `discardRead`/`discardHead`. Only the owning thread touches the maps; a worker
/// touches only its own slot.
///
/// A read or head worker runs under the background owner of the thread that hinted it (`OwnerScope::effectiveCheck`), so
/// that owner's check must stay callable until the destructor returns. A `startJob` worker runs under none.
class GcReadAhead
{
public:
    GcReadAhead(CasOperation & op_, CasRequests & requests_, ThreadPool & pool_, size_t concurrency_);
    ~GcReadAhead();

    GcReadAhead(const GcReadAhead &) = delete;
    GcReadAhead & operator=(const GcReadAhead &) = delete;

    void hintRead(const String & key, ReadFamily family = ReadFamily::Other);
    void hintHead(const String & key, ReadFamily family = ReadFamily::Other);

    std::optional<Object> takeRead(const String & key, ReadFamily family = ReadFamily::Other);
    std::optional<Meta> takeHead(const String & key, ReadFamily family = ReadFamily::Other);

    /// The body of a hinted read whose worker already answered present, without taking it. Null when `key` is not
    /// hinted, not answered yet, answered absent, or failed. Never blocks and counts nothing. Owner thread only; the
    /// pointer is valid until `key` is taken or discarded.
    const Object * peekRead(const String & key) const;

    /// Starts counting tagged reads on this object; off until called, and then an untagged read is still
    /// not counted, polls nothing and reads no clock. Per family: `issued` counts accepted hints and inline
    /// takes; `takes` every take, absent or throwing included; `awaited` inline takes and hinted takes
    /// whose result was not ready at one poll before `get`; `unhinted` the inline takes; `wait_ns` the time from the take's entry
    /// to its result (the whole read when inline), and the wait of a discard of the family's slot; `apply_ns` the time from a take's return to the next tagged take
    /// or `closeApply`, less the timed discard waits and the job waits. Owner thread only; `clock` is the seam for a fake clock.
    void enableFamilyAccounting(UInt64 (*clock)() noexcept = &steadyNowNs);
    /// Ends the open apply interval, so time after this point is charged to no family.
    void closeApply();
    const ReadFamilyStats & familyStats(ReadFamily family) const { return stats[static_cast<size_t>(family)]; }

    /// Drops a hinted key the caller will never take. The request is already in flight or done; the
    /// wait is bounded by that one request, and its result and its exception are dropped. The exception is dropped because no
    /// sequential walk would have issued this request, so none could have failed on it; the fence and
    /// the budget are re-observed by the very next request anyway. A key nobody hinted is a no-op.
    void discardRead(const String & key);
    void discardHead(const String & key);

    /// Runs one job under the round's admitted generation: on the pool, or here before returning at concurrency 1,
    /// where a throwing job throws from `startJob` itself. On the pool the returned function waits for the answer or
    /// rethrows. Call it once, on the owning thread, while this object lives.
    /// Once a job on the pool throws, a job that starts later sends nothing and rethrows that first exception, so the
    /// caller sees the store's error whichever answer it takes first. The destructor waits for every untaken job; a
    /// job that has not started by then does nothing, so a round that fails on its own thread starts no more jobs.
    template <typename Answer>
    std::function<Answer()> startJob(std::function<Answer(CasOperation &)> request)
    {
        if (concurrency <= 1)
        {
            std::optional<Answer> answer;
            runTimedJob([&] { answer = request(op); });
            return [result = std::move(*answer)] { return result; };
        }
        auto answer = std::make_shared<std::optional<Answer>>();
        const uint64_t id = submitJob([answer, fn = std::move(request)](CasOperation & worker) { *answer = fn(worker); });
        return [this, id, answer]
        {
            awaitJob(id);
            if (!answer->has_value())
                throwSkippedJobTaken();
            return std::move(**answer);
        };
    }

    /// Jobs that have not started do nothing from now on; running jobs finish. Call when no answer of a job that has
    /// not started will be taken.
    /// Hinted reads and `HEAD`s still run.
    void abandonJobs() { job_failure->abandoned.store(true); }

    /// Jobs started on the pool whose answer is not taken yet; for tests.
    size_t untakenJobs() const { return jobs.size(); }

    /// Owner-thread time spent on job answers, through `clock_ns`; zero while accounting is off.
    struct JobWaits
    {
        UInt64 wait_ns = 0;
    };
    const JobWaits & jobWaits() const { return job_waits; }

    /// Hinted but not yet taken, both verbs together: what a hinting site throttles itself against.
    size_t pending() const { return reads.size() + heads.size(); }
    /// Hinted HEADs of one family not yet taken. Each family of the reduce throttles on its own count.
    size_t pendingHeads(ReadFamily family) const { return head_slots_by_family[static_cast<size_t>(family)]; }

    /// How many requests a hinting site should keep in flight. Zero at concurrency 1, which is what
    /// makes every `while (pending() < window())` loop hint nothing at all on the sequential setting.
    size_t window() const { return concurrency <= 1 ? 0 : 4 * concurrency; }

    /// How many jobs the fold keeps unanswered. It equals `window` except at width 1, where the hint window is 0 and
    /// the job window is 1. Above width 1 it exceeds the width on purpose: answers are taken in send order, so a window
    /// equal to the width would leave threads idle behind one slow request.
    size_t jobWindow() const { return std::max<size_t>(1, window()); }

private:
    /// The worker writes `result` before it completes `promise`, so a ready `future` makes `result` readable on the
    /// owner thread without taking it. A worker exception travels through `promise` and leaves `result` empty.
    template <typename T>
    struct Slot
    {
        std::optional<T> result;
        std::promise<void> promise;
        std::future<void> future;
        ReadFamily family = ReadFamily::Other;
        Slot() : future(promise.get_future()) {}
    };

    template <typename T>
    using Slots = std::unordered_map<String, std::shared_ptr<Slot<T>>>;

    template <typename T, typename Request>
    void hint(Slots<T> & slots, const String & key, Request request, ReadFamily family);

    template <typename T, typename Inline>
    std::optional<T> take(Slots<T> & slots, const String & key, Inline inline_request, ReadFamily family);

    bool accounts(ReadFamily family) const { return clock_ns != nullptr && family != ReadFamily::Other; }
    void closeApplyAt(UInt64 now_ns);
    /// Adds the owner's wait since `wait_from_ns` to `wait_ns` and moves the open apply interval past it, so a wait
    /// that is not a take is not charged to apply as well.
    void addWait(UInt64 & wait_ns, UInt64 wait_from_ns);

    template <typename T>
    void discard(Slots<T> & slots, const String & key);

    /// Runs `run` here and charges its time to `job_waits`.
    /// `run` takes no tagged read of this object while it runs inline.
    void runTimedJob(const std::function<void()> & run);
    /// Schedules `body` on the pool and returns the id its answer is taken by. Shared by every `Answer` type.
    uint64_t submitJob(std::function<void(CasOperation &)> body);
    /// Waits for the job `id`, charges the wait to `job_waits`, releases the job and rethrows its exception.
    void awaitJob(uint64_t id);

    /// A job skipped after `abandonJobs` has no answer to take.
    [[noreturn]] static void throwSkippedJobTaken();

    CasOperation & op;
    CasRequests & requests;
    ThreadPool & pool;
    const size_t concurrency;
    /// The generation the caller's operation was admitted under. A worker resumes under exactly this
    /// one, so a fence that moves under the round fails a worker's request the way it fails the
    /// round's own -- never with a fresher admission the round itself would not have had.
    const uint64_t generation;

    /// Shared with the jobs. `first` is the first exception of a job on the pool, read after the answers are taken.
    /// `abandoned` is set by `abandonJobs` and carries no exception: nobody takes the answers of jobs not started.
    struct JobFailure
    {
        std::mutex mutex;
        std::exception_ptr first;
        std::atomic<bool> failed{false};
        std::atomic<bool> abandoned{false};
    };

    Slots<Object> reads;
    Slots<Meta> heads;
    std::array<size_t, static_cast<size_t>(ReadFamily::Other) + 1> head_slots_by_family{};
    std::unordered_map<uint64_t, std::future<void>> jobs;
    uint64_t next_job = 0;
    const std::shared_ptr<JobFailure> job_failure = std::make_shared<JobFailure>();

    /// Null while accounting is off.
    UInt64 (*clock_ns)() noexcept = nullptr;
    std::array<ReadFamilyStats, static_cast<size_t>(ReadFamily::Other) + 1> stats{};
    JobWaits job_waits;
    std::optional<ReadFamily> apply_family;
    UInt64 apply_since_ns = 0;
};

}
