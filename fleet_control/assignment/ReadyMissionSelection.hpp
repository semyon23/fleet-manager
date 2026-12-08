#pragma once

#include "missions/Mission.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>

namespace assignment {

inline constexpr std::size_t kReadyMissionWindow = 8;
inline constexpr std::int64_t kReadyMissionAgeGapMs = 5'000;

// На входе непустой остаток очереди MissionStore, отсортированный по приоритету
// и времени создания. evaluate возвращает лучшего робота для миссии вместе с
// необязательным ETA. Оценка использует текущий снимок и ничего не назначает.
template <typename Evaluate>
auto select_ready_mission(std::span<Mission* const> queue, Evaluate&& evaluate) {
    constexpr double infinity = std::numeric_limits<double>::infinity();
    const Mission& oldest = *queue.front();
    auto best = evaluate(oldest, infinity);
    std::size_t selected = 0;
    if (!best || !oldest.requested_robot_id.empty()) {
        return std::pair{selected, std::move(best)};
    }

    const auto count = std::min(queue.size(), kReadyMissionWindow);
    for (std::size_t i = 1; i < count; ++i) {
        const Mission& candidate = *queue[i];
        // Сохраняем старшинство между партиями и порядок ручных назначений.
        if (candidate.priority != oldest.priority || !candidate.requested_robot_id.empty() ||
            candidate.created_at_ms - oldest.created_at_ms > kReadyMissionAgeGapMs) break;
        if (candidate.map_id != oldest.map_id) continue;

        const double limit = best->seconds.value_or(infinity);
        if (limit == 0) break;
        auto next = evaluate(candidate, limit);
        // Равный ETA и неизвестное ожидание сохраняют позицию в очереди.
        if (next && next->seconds && *next->seconds < limit) {
            best = std::move(next);
            selected = i;
        }
    }
    return std::pair{selected, std::move(best)};
}

}  // namespace assignment
