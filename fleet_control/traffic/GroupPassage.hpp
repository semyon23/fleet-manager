#pragma once

#include "traffic/GrantWait.hpp"
#include "traffic/ReservationTable.hpp"

#include <algorithm>
#include <array>
#include <numeric>
#include <optional>
#include <span>
#include <utility>

namespace traffic {

struct PassageTiming {
    Time entry; // От текущего кадра до первого общего узла.
    Time crossing; // От входа до границы, на которой можно остановиться.
    GrantRank rank;
    bool can_go_first; // Проверка выданных резервов и выезда на текущем снимке.
};

inline constexpr std::size_t max_passage_group = 6;

// Сравниваем порядки проезда одной группы. Возвращаем только голову очереди:
// последующие разрешения рассчитываются по новому состоянию и резервам.
inline std::optional<std::size_t> first_passage(std::span<const PassageTiming> group) {
    if (group.empty() || group.size() > max_passage_group) return std::nullopt;

    constexpr Time clearance_margin = 3'000;
    constexpr Time close_result = 1'000;
    using Score = std::pair<Time, Time>; // Время освобождения всей группой и сумма ожиданий.
    constexpr Score impossible{kForever, kForever};
    std::array<Score, max_passage_group> best;
    best.fill(impossible);
    std::array<std::size_t, max_passage_group> order;
    const auto permutation = std::span(order).first(group.size());
    std::iota(permutation.begin(), permutation.end(), std::size_t{0});
    do {
        if (!group[order[0]].can_go_first) continue;
        Time free_at = 0;
        Time wait = 0;
        for (const auto index : permutation) {
            const auto& request = group[index];
            const auto entry = std::max(free_at, request.entry);
            if (request.crossing >= kForever - clearance_margin - entry) {
                free_at = kForever;
                break;
            }
            const auto delay = entry - request.entry;
            wait += std::min(delay, kForever - wait);
            free_at = entry + request.crossing + clearance_margin;
        }
        best[order[0]] = std::min(best[order[0]], Score{free_at, wait});
    } while (std::next_permutation(permutation.begin(), permutation.end()));

    const auto fastest = std::ranges::min_element(best)->first;
    if (fastest == kForever) return std::nullopt;
    const auto competitive = [&](const Score& score) {
        return score.first != kForever && score.first - fastest <= close_result;
    };
    Time least_wait = kForever;
    for (const auto& score : best)
        if (competitive(score)) least_wait = std::min(least_wait, score.second);

    std::optional<std::size_t> first;
    for (std::size_t i = 0; i < group.size(); ++i) {
        if (!competitive(best[i]) || best[i].second - least_wait > close_result) continue;
        if (!first || group[i].rank > group[*first].rank ||
            (group[i].rank == group[*first].rank && best[i] < best[*first])) first = i;
    }
    return first;
}

} // namespace traffic
