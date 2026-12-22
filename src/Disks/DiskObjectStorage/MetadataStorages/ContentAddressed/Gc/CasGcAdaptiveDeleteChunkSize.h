#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace DB::Cas
{

/// Default of `gc_blob_delete_max_keys_in_flight`: what AWS S3 takes on a fresh prefix without refusing whole requests.
inline constexpr size_t kBlobKeysInFlightDefault = 3072;
/// Answered regular requests a ceiling holds after a bad answer. Each bad answer makes the next hold four times longer,
/// within these bounds.
inline constexpr size_t kBlobChunkCeilingHoldMin = 256;
inline constexpr size_t kBlobChunkCeilingHoldMax = 4096;
/// Fewest workers of a wave that runs trial rounds: fewer leave too few regular requests beside the trial ones.
inline constexpr size_t kBlobTrialMinWorkers = 8;
/// Trial requests in flight per tried size.
inline constexpr size_t kBlobTrialWorkersPerSize = 2;
/// Answered regular requests after a round that moved nothing before the next round, and after a move before a verdict
/// may move the size back.
inline constexpr size_t kBlobTrialPause = 256;
/// Provisional, fitted to the time per key of AWS S3 and RustFS: answers per tried size that end a round, the factor
/// to the larger tried size, and the share of the regular time per key a tried size must not exceed to win.
inline constexpr size_t kBlobTrialSamples = 4;
inline constexpr size_t kBlobTrialStep = 4;
inline constexpr uint64_t kBlobTrialWinNumerator = 4;
inline constexpr uint64_t kBlobTrialWinDenominator = 5;
/// Answers of regular requests of the whole current size, taken during a round, that the round waits for besides the
/// trial answers: tried sizes that answer fast would otherwise end the round before any regular request answered.
inline constexpr size_t kBlobTrialRegularSamples = 8;

/// Keys per delete request. All workers send the current size, which starts at the configured value.
/// On a large wave with enough workers a trial round sends a few requests of two other sizes beside the regular ones,
/// `kBlobTrialStep` times the size and one key, and moves the size to a tried size whose time per key is clearly lower.
/// A bad answer (slower than half the attempt timeout, a retryable per-key error, or a retryable failure of the whole
/// request, a one-key request that ran out of retries included) sets a ceiling at the last size that worked below the
/// request and holds it for a number of answered regular requests. Every change of the size or the ceiling ends the
/// running round, and only a request taken after the last change says anything: a late answer of an older one is
/// ignored. Not thread-safe.
class AdaptiveDeleteChunkSize
{
public:
    enum class Kind : uint8_t
    {
        Regular,
        TrialLarger,
        TrialSingle,
        /// The configured size again after a hold, sent by one worker while the others keep the lowered size.
        Recovery,
    };

    struct ChunkParams
    {
        size_t keys = 0;
        Kind kind = Kind::Regular;
        /// A regular request of the whole current size: only its answer is a sample of the current size.
        bool full = false;
        /// The number of changes of the size or the ceiling before the chunk was taken.
        uint64_t changes_at_take = 0;
        /// The trial round running when the chunk was taken.
        uint64_t round_at_take = 0;

        bool trial() const { return kind == Kind::TrialLarger || kind == Kind::TrialSingle; }
    };

    AdaptiveDeleteChunkSize() = default;
    explicit AdaptiveDeleteChunkSize(size_t initial_keys_, size_t max_keys_in_flight_ = kBlobKeysInFlightDefault)
        : initial_keys(initial_keys_), keys(initial_keys_), max_keys_in_flight(max_keys_in_flight_)
    {
    }

    /// Keys of a regular request: the current size within `limit`, the ceiling and the bound of the last wave.
    size_t next(size_t limit) const { return std::min(current(), std::max<size_t>(limit, 1)); }
    /// The largest size used or tried while the hold lasts, 0 when there is none.
    size_t ceiling() const { return ceiling_keys; }
    /// Answered regular requests still needed before the hold ends and the ceiling, if any, goes away.
    size_t ceilingHold() const { return hold_left; }
    /// The length of the hold the next bad answer starts.
    size_t nextHold() const { return hold_length; }
    /// Bad answers that set or lowered the ceiling.
    uint64_t lowerings() const { return ceiling_lowerings; }
    bool trialRunning() const { return larger.keys || single.keys; }
    size_t trialLargerSlotsForTest() const { return in_flight[static_cast<size_t>(Kind::TrialLarger)]; }

    /// Bound the request size by `limit` and `max_keys_in_flight / workers`. Trial rounds require at least
    /// `kBlobTrialMinWorkers` workers, a limit above one and enough entries for a size comparison.
    /// A wave that cannot run trials may send a recovery request after a hold.
    void configureForWave(size_t limit, size_t workers, size_t entry_count);
    /// Discard incomplete trial samples. The learned size, ceiling and remaining hold carry over to the next wave.
    void discardIncompleteChunkSizeComparison() { endRound(); }

    /// `max_keys_allowed_for_chunk` accounts for the current work item's limit and unassigned keys.
    /// `max_keys_per_assignment` spreads work across a pass. Trial admission uses `queued_keys` from the entire queue.
    /// Every chunk taken must end in exactly one of the calls below.
    ChunkParams take(size_t max_keys_allowed_for_chunk, size_t max_keys_per_assignment, size_t queued_keys);

    /// The store answered every key after `elapsed`. Over half of `attempt_timeout_ms` is a bad answer.
    void onAnswered(const ChunkParams & chunk, std::chrono::microseconds elapsed, uint64_t attempt_timeout_ms);
    /// The whole request failed in the store or the transport: a bad answer. Returns the most keys a request may carry
    /// when the chunk's keys are sent again.
    size_t onFailed(const ChunkParams & chunk);
    /// The store answered some keys and returned a retryable error for the others: a bad answer.
    void onPartlyAnswered(const ChunkParams & chunk);
    /// The chunk ended without telling anything about the size: a final failure that a retry would repeat, or its
    /// worker failed. After a recovery request the next one waits for the end of a hold.
    void onAbandoned(const ChunkParams & chunk);

private:
    /// Elapsed time and keys of the answers a trial round measured for one size. A sample counts at most `kMaxSampleUs`
    /// (about 12 days): with at most `kBlobTrialSamples` answers per tried size and fewer than 2^64 regular answers,
    /// every product of the verdict stays below 2^128.
    struct Sums
    {
        static constexpr uint64_t kMaxSampleUs = 1ULL << 40;

        unsigned __int128 elapsed_us = 0;
        unsigned __int128 keys = 0;

        void add(uint64_t elapsed, uint64_t chunk_keys);
    };
    /// One tried size of a round; `keys` is 0 when the round skips it or no round runs.
    struct Arm
    {
        size_t keys = 0;
        Sums sums;
        size_t taken = 0;
        size_t answered = 0;
    };

    size_t initial_keys = 1;
    size_t keys = 1;
    /// A heuristic for one GC; other traffic shares the store.
    size_t max_keys_in_flight = kBlobKeysInFlightDefault;
    size_t wave_limit = std::numeric_limits<size_t>::max();
    size_t wave_bound = std::numeric_limits<size_t>::max();
    size_t wave_workers = 1;
    /// Whether the running wave runs trial rounds.
    bool can_compare_chunk_sizes = false;
    uint64_t changes = 0;

    size_t ceiling_keys = 0;
    size_t hold_left = 0;
    size_t hold_length = kBlobChunkCeilingHoldMin;
    uint64_t ceiling_lowerings = 0;
    /// The ceiling the last hold removed, until `kBlobChunkCeilingHoldMin` clean regular requests above it reset
    /// `hold_length`.
    size_t old_ceiling = 0;
    size_t clean_above_old_ceiling = 0;
    /// The size the last verdict moved from, 0 when the last change of the size was not a verdict.
    size_t moved_from = 0;
    /// Regular answers still needed before a verdict may move the size the other way than the last one.
    size_t reversal_guard_left = 0;
    /// The last hold ended below the configured size and no recovery request was taken since.
    bool recovery_due = false;
    /// Trial and recovery requests in flight by kind, whatever round took them: only the end of a request frees its slot.
    std::array<size_t, 4> in_flight{};

    uint64_t rounds = 0;
    size_t pause_left = 0;
    Arm larger;
    Arm single;
    Sums regular;
    size_t regular_answered = 0;

    size_t current() const;
    bool fresh(const ChunkParams & chunk) const { return chunk.changes_at_take == changes; }
    bool inRunningRound(const ChunkParams & chunk) const { return trialRunning() && chunk.round_at_take == rounds; }
    Arm & armOf(const ChunkParams & chunk) { return chunk.kind == Kind::TrialLarger ? larger : single; }
    size_t & inFlight(Kind kind) { return in_flight[static_cast<size_t>(kind)]; }
    size_t largerTrialKeys() const;
    /// Keys a wave must still hold to admit a trial round around the current size.
    size_t trialAdmissionKeys() const;
    void startRoundIfDue(size_t keys_left);
    void endRound();
    /// Frees the slot of a trial or recovery request; every end of a request calls it once.
    void release(const ChunkParams & chunk);
    void countRegularAnswer(const ChunkParams & chunk, uint64_t elapsed_us);
    void countTrialAnswer(const ChunkParams & chunk, uint64_t elapsed_us);
    bool roundComplete() const;
    void decideRound();
    /// The only writer of `keys` and `ceiling_keys`. Ends the running round and makes every request in flight stale.
    /// `verdict_from` is the size a verdict moves from, 0 for any other change; a change of the ceiling alone keeps the
    /// last verdict.
    void change(size_t new_keys, size_t new_ceiling, size_t verdict_from = 0);
    void onBadAnswer(const ChunkParams & chunk);
    void endHold();

    /// A wave without trial rounds has no other way back to the configured size after a hold. One request of that size
    /// goes out per hold while the others keep the lowered size, so a store that refuses it costs one request per hold.
    size_t recoveryKeys(size_t fits) const;
    void onRecoveryAnswered(const ChunkParams & chunk);
};

}
