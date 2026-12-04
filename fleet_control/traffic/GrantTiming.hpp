#pragma once

#include "traffic/GrantWait.hpp"

namespace traffic {

using GrantClock = std::chrono::steady_clock;
using GrantTime = GrantClock::time_point;

inline std::int64_t grant_us(GrantTime from, GrantTime to) noexcept {
    return std::chrono::duration_cast<std::chrono::microseconds>(to - from).count();
}

// Два наблюдения планировщика ограничивают окно ожидания. Момент фактического
// освобождения проезда между проходами неизвестен.
struct GrantBlockSample {
    GrantTime first_denial;
    GrantTime last_denial;
};

class GrantBlockWindow {
public:
    void observe(GrantWait::Position position, bool waiting) noexcept {
        if (!waiting || position != position_) sample_.reset();
        position_ = position;
    }

    void denied(GrantTime at) noexcept {
        if (sample_) sample_->last_denial = at;
        else sample_ = GrantBlockSample{at, at};
    }

    std::optional<GrantBlockSample> sample() const noexcept { return sample_; }
    void reset() noexcept { sample_.reset(); }

private:
    GrantWait::Position position_{};
    std::optional<GrantBlockSample> sample_;
};

enum class GrantKind { Extension, Detour, Deadlock, Recovery };

struct GrantDecision {
    GrantKind kind;
    GrantTime planning_started;
    GrantTime ready;
    std::int64_t ready_unix_us;
    std::uint64_t boundary_wait_ms;
    std::optional<GrantBlockSample> blocked;
    std::uint32_t step_attempt;
};

inline GrantDecision grant_decision(GrantKind kind, GrantTime started, std::uint64_t wait_ms,
                                    std::uint32_t step_attempt, std::optional<GrantBlockSample> blocked = {}) {
    return {kind, started, GrantClock::now(), std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count(), wait_ms, blocked, step_attempt};
}

struct GrantTiming {
    GrantDecision decision;
    GrantTime queued;
    std::size_t tracked_extensions; // Все команды в памяти control, включая ожидающие подтверждения.
    std::uint32_t attempts = 0;
};

struct GrantDurations {
    std::int64_t planning_us;
    std::int64_t enqueue_us;
    std::int64_t command_age_us; // Возраст команды при взятии из очереди, включая предыдущие попытки.
    std::int64_t precheck_us;
    std::int64_t journal_us;
    std::int64_t recheck_us;
    std::int64_t rpc_us;
    std::int64_t ready_to_end_us;
    std::int64_t observed_block_us;
    std::int64_t last_denial_to_ready_us;
};

// Снимок переживает await. Каждая попытка получает своё время начала,
// сохраняя исходные отметки решения и постановки команды.
struct GrantAttempt {
    GrantTiming command;
    GrantTime picked;
    GrantTime journal_started{};
    GrantTime journal_finished{};
    std::optional<GrantTime> rpc_started;

    GrantDurations durations(GrantTime finished) const noexcept {
        const auto& d = command.decision;
        return {
            grant_us(d.planning_started, d.ready),
            grant_us(d.ready, command.queued),
            grant_us(command.queued, picked),
            grant_us(picked, journal_started),
            grant_us(journal_started, journal_finished),
            rpc_started ? grant_us(journal_finished, *rpc_started) : -1,
            rpc_started ? grant_us(*rpc_started, finished) : -1,
            grant_us(d.ready, finished),
            d.blocked ? grant_us(d.blocked->first_denial, d.blocked->last_denial) : -1,
            d.blocked ? grant_us(d.blocked->last_denial, d.ready) : -1
        };
    }
};

inline GrantAttempt begin_grant_attempt(GrantTiming& command, GrantTime picked) noexcept {
    ++command.attempts;
    return {command, picked};
}

} // namespace traffic
