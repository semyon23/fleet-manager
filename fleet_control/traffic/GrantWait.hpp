#pragma once

#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace traffic {

struct GrantRank {
    std::uint64_t score;
    std::uint64_t wait_ms;
    auto operator<=>(const GrantRank&) const = default;
};

// Один экземпляр на план миссии. Момент назначения миссии в расчёт не входит.
class GrantWait {
public:
    using Clock = std::chrono::steady_clock;

    struct Position {
        std::size_t step;
        std::uint32_t attempt;
        std::uint32_t node_index;
        bool operator==(const Position&) const = default;
    };

    void observe(Position position, bool waiting, Clock::time_point now) {
        if (pending_ && pending_->position != position) pending_.reset();
        if (waiting && !pending_) pending_ = Pending{position, now};
    }

    GrantRank rank(std::uint32_t priority, Clock::time_point now) const {
        const auto elapsed = pending_ && now > pending_->since
            ? std::chrono::duration_cast<std::chrono::milliseconds>(now - pending_->since).count()
            : 0;
        const auto wait_ms = static_cast<std::uint64_t>(elapsed);
        // При одинаковой оценке победит тот, у кого больше wait_ms.
        return {priority + wait_ms / 30'000, wait_ms};
    }

private:
    struct Pending {
        Position position;
        Clock::time_point since;
    };
    std::optional<Pending> pending_;
};

} // namespace traffic
