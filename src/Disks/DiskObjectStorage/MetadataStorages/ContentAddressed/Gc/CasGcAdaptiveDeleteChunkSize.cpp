#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcAdaptiveDeleteChunkSize.h>

#include <base/defines.h>

namespace DB::Cas
{

void AdaptiveDeleteChunkSize::Sums::add(const uint64_t elapsed, const uint64_t chunk_keys)
{
    elapsed_us += std::min(elapsed, kMaxSampleUs);
    keys += chunk_keys;
}

void AdaptiveDeleteChunkSize::configureForWave(const size_t limit, const size_t workers, const size_t entry_count)
{
    wave_limit = std::max<size_t>(limit, 1);
    wave_workers = std::max<size_t>(workers, 1);
    wave_bound = std::min(wave_limit, std::max<size_t>(1, max_keys_in_flight / wave_workers));
    can_compare_chunk_sizes = wave_workers >= kBlobTrialMinWorkers && wave_limit > 1 && entry_count >= trialAdmissionKeys();
}

size_t AdaptiveDeleteChunkSize::current() const
{
    const size_t held = ceiling_keys ? std::min(keys, ceiling_keys) : keys;
    return std::clamp<size_t>(held, 1, wave_bound);
}

size_t AdaptiveDeleteChunkSize::largerTrialKeys() const
{
    return std::min(kBlobTrialStep * current(), wave_bound);
}

size_t AdaptiveDeleteChunkSize::trialAdmissionKeys() const
{
    /// Four passes of every worker at the current size, then each tried size's samples.
    return kBlobTrialSamples * (wave_workers * current() + largerTrialKeys() + 1);
}

void AdaptiveDeleteChunkSize::startRoundIfDue(const size_t keys_left)
{
    if (trialRunning() || pause_left || !can_compare_chunk_sizes || keys_left < trialAdmissionKeys())
        return;
    const size_t size = current();
    const auto tried = [&](const size_t trial_keys) -> size_t
    {
        return trial_keys == size || (ceiling_keys && trial_keys > ceiling_keys) ? 0 : trial_keys;
    };
    const size_t larger_keys = tried(largerTrialKeys());
    const size_t single_keys = tried(1);
    if (!larger_keys && !single_keys)
        return;
    ++rounds;
    larger = {};
    larger.keys = larger_keys;
    single = {};
    single.keys = single_keys;
    regular = {};
    regular_answered = 0;
}

void AdaptiveDeleteChunkSize::endRound()
{
    larger = {};
    single = {};
    regular = {};
    regular_answered = 0;
}

AdaptiveDeleteChunkSize::ChunkParams AdaptiveDeleteChunkSize::take(
    const size_t max_keys_allowed_for_chunk, const size_t max_keys_per_assignment, const size_t queued_keys)
{
    startRoundIfDue(queued_keys);
    const size_t fits = std::min(max_keys_allowed_for_chunk, std::max<size_t>(max_keys_per_assignment, 1));
    /// The tried size with fewer requests taken goes first, the larger one on a tie.
    Arm * arm = nullptr;
    Kind arm_kind = Kind::Regular;
    for (const Kind kind : {Kind::TrialLarger, Kind::TrialSingle})
    {
        Arm & candidate = kind == Kind::TrialLarger ? larger : single;
        const bool open = candidate.keys && candidate.taken < kBlobTrialSamples
            && inFlight(kind) < kBlobTrialWorkersPerSize && candidate.keys <= fits;
        if (open && (!arm || candidate.taken < arm->taken))
        {
            arm = &candidate;
            arm_kind = kind;
        }
    }
    if (arm)
    {
        ++arm->taken;
        ++inFlight(arm_kind);
        return ChunkParams{.keys = arm->keys, .kind = arm_kind, .changes_at_take = changes, .round_at_take = rounds};
    }
    if (const size_t recovery_keys = recoveryKeys(fits))
    {
        recovery_due = false;
        ++inFlight(Kind::Recovery);
        return ChunkParams{.keys = recovery_keys, .kind = Kind::Recovery, .changes_at_take = changes, .round_at_take = rounds};
    }
    const size_t size = next(wave_limit);
    const size_t keys_now = std::min(size, fits);
    return ChunkParams{
        .keys = keys_now, .kind = Kind::Regular, .full = keys_now == size, .changes_at_take = changes, .round_at_take = rounds};
}

void AdaptiveDeleteChunkSize::release(const ChunkParams & chunk)
{
    if (chunk.kind == Kind::Regular)
        return;
    size_t & slots = inFlight(chunk.kind);
    chassert(slots > 0);
    if (slots)
        --slots;
}

void AdaptiveDeleteChunkSize::onAnswered(
    const ChunkParams & chunk, const std::chrono::microseconds elapsed, const uint64_t attempt_timeout_ms)
{
    release(chunk);
    if (!fresh(chunk))
        return;
    const uint64_t elapsed_us = static_cast<uint64_t>(std::max<int64_t>(elapsed.count(), 0));
    /// Slower than half the attempt timeout; 128 bits because the timeout setting has no upper bound.
    if (static_cast<unsigned __int128>(elapsed_us) * 2 > static_cast<unsigned __int128>(attempt_timeout_ms) * 1000)
        onBadAnswer(chunk);
    else if (chunk.kind == Kind::Regular)
        countRegularAnswer(chunk, elapsed_us);
    else if (chunk.kind == Kind::Recovery)
        onRecoveryAnswered(chunk);
    else if (inRunningRound(chunk))
        countTrialAnswer(chunk, elapsed_us);
}

size_t AdaptiveDeleteChunkSize::onFailed(const ChunkParams & chunk)
{
    release(chunk);
    if (fresh(chunk))
        onBadAnswer(chunk);
    return std::max<size_t>(1, chunk.keys / 2);
}

void AdaptiveDeleteChunkSize::onPartlyAnswered(const ChunkParams & chunk)
{
    release(chunk);
    if (fresh(chunk))
        onBadAnswer(chunk);
}

void AdaptiveDeleteChunkSize::onAbandoned(const ChunkParams & chunk)
{
    release(chunk);
    /// Another worker may take the request the round still needs.
    if (chunk.trial() && inRunningRound(chunk))
        --armOf(chunk).taken;
    /// A final failure would repeat on the next recovery request, so it waits for the end of a full hold.
    if (chunk.kind == Kind::Recovery && fresh(chunk))
        hold_left = hold_length;
}

void AdaptiveDeleteChunkSize::countRegularAnswer(const ChunkParams & chunk, const uint64_t elapsed_us)
{
    const bool sample = chunk.full && inRunningRound(chunk);
    if (sample)
    {
        regular.add(elapsed_us, chunk.keys);
        ++regular_answered;
    }
    if (old_ceiling && chunk.keys > old_ceiling && ++clean_above_old_ceiling >= kBlobChunkCeilingHoldMin)
    {
        hold_length = kBlobChunkCeilingHoldMin;
        old_ceiling = 0;
        clean_above_old_ceiling = 0;
    }
    if (!trialRunning() && pause_left)
        --pause_left;
    if (reversal_guard_left)
        --reversal_guard_left;
    if (hold_left && --hold_left == 0)
        endHold();
    /// After the countdowns: this answer counts toward the reversal guard the verdict checks.
    if (sample && roundComplete())
        decideRound();
}

void AdaptiveDeleteChunkSize::countTrialAnswer(const ChunkParams & chunk, const uint64_t elapsed_us)
{
    Arm & arm = armOf(chunk);
    arm.sums.add(elapsed_us, chunk.keys);
    ++arm.answered;
    if (roundComplete())
        decideRound();
}

bool AdaptiveDeleteChunkSize::roundComplete() const
{
    const auto done = [](const Arm & a) { return !a.keys || a.answered >= kBlobTrialSamples; };
    return trialRunning() && done(larger) && done(single) && regular_answered >= kBlobTrialRegularSamples;
}

void AdaptiveDeleteChunkSize::decideRound()
{
    using Wide = unsigned __int128;
    const auto wins = [&](const Arm & arm)
    {
        if (!arm.keys || !arm.sums.elapsed_us || !arm.sums.keys || !regular.elapsed_us || !regular.keys)
            return false;
        return Wide{kBlobTrialWinDenominator} * arm.sums.elapsed_us * regular.keys
            <= Wide{kBlobTrialWinNumerator} * regular.elapsed_us * arm.sums.keys;
    };
    const Arm * winner = nullptr;
    if (wins(larger) && wins(single))
        winner = Wide{single.sums.elapsed_us} * larger.sums.keys < Wide{larger.sums.elapsed_us} * single.sums.keys ? &single : &larger;
    else if (wins(larger))
        winner = &larger;
    else if (wins(single))
        winner = &single;

    size_t new_keys = winner ? winner->keys : 0;
    /// A size cheap for two trial workers can be dear for all of them; turning straight back would flip every round.
    if (new_keys && reversal_guard_left && (new_keys < current()) == (moved_from < keys))
        new_keys = 0;
    if (!new_keys)
    {
        endRound();
        pause_left = kBlobTrialPause;
        return;
    }
    change(new_keys, ceiling_keys, current());
    pause_left = 0;
}

void AdaptiveDeleteChunkSize::change(const size_t new_keys, const size_t new_ceiling, const size_t verdict_from)
{
    /// A change of the ceiling alone keeps the last verdict and its guard.
    if (verdict_from || new_keys != keys)
    {
        moved_from = verdict_from;
        reversal_guard_left = verdict_from ? kBlobTrialPause : 0;
    }
    keys = new_keys;
    ceiling_keys = new_ceiling;
    recovery_due = false;
    ++changes;
    endRound();
}

void AdaptiveDeleteChunkSize::onBadAnswer(const ChunkParams & chunk)
{
    if (wave_limit <= 1)
        return;
    const size_t size = current();
    /// The last size that worked below the request.
    size_t worked = std::max<size_t>(1, chunk.keys / 4);
    if (chunk.kind == Kind::TrialLarger || chunk.kind == Kind::Recovery)
        worked = size;
    else if (moved_from && moved_from < size && chunk.keys == size)
        worked = moved_from;
    const size_t new_ceiling = ceiling_keys ? std::min(ceiling_keys, worked) : worked;
    hold_left = hold_length;
    hold_length = std::min(hold_length * 4, kBlobChunkCeilingHoldMax);
    old_ceiling = 0;
    clean_above_old_ceiling = 0;
    ++ceiling_lowerings;
    /// A lower size starts the next round at once; the same size waits as after a round that moved nothing.
    pause_left = new_ceiling < size ? 0 : kBlobTrialPause;
    change(std::min(keys, new_ceiling), new_ceiling);
}

void AdaptiveDeleteChunkSize::endHold()
{
    /// A hold after an abandoned recovery request has no ceiling and keeps the one the hold before it removed.
    if (ceiling_keys)
    {
        old_ceiling = ceiling_keys;
        clean_above_old_ceiling = 0;
    }
    change(keys, 0);
    recovery_due = keys < initial_keys;
}

size_t AdaptiveDeleteChunkSize::recoveryKeys(const size_t fits) const
{
    if (!recovery_due || can_compare_chunk_sizes || in_flight[static_cast<size_t>(Kind::Recovery)])
        return 0;
    const size_t configured = std::clamp<size_t>(initial_keys, 1, wave_bound);
    return configured > current() && configured <= fits ? configured : 0;
}

void AdaptiveDeleteChunkSize::onRecoveryAnswered(const ChunkParams & chunk)
{
    change(chunk.keys, ceiling_keys);
}

}
