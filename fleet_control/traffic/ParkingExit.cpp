#include "ParkingExit.hpp"

#include <unordered_set>

namespace traffic {

bool parking_exit_available(routing::Router& router, const ParkingContinuation& step,
                            std::span<const std::uint32_t> parked) {
    const std::unordered_set<std::uint32_t> occupied(parked.begin(), parked.end());
    if (occupied.contains(step.from) || occupied.contains(step.goal)) return false;
    return router.route(step.from, std::span(&step.goal, 1),
        [&](std::uint32_t, std::uint32_t to) { return !occupied.contains(to); }).has_value();
}

std::optional<std::size_t> parking_blocks_exit(
    routing::Router& router, std::uint32_t parking,
    std::span<const std::uint32_t> parked,
    std::span<const ParkingContinuation> continuations) {
    if (continuations.empty()) return std::nullopt;
    const std::unordered_set<std::uint32_t> occupied(parked.begin(), parked.end());
    if (occupied.contains(parking)) return std::nullopt;

    const routing::Router::AllowEdge before = [&](std::uint32_t, std::uint32_t to) {
        return !occupied.contains(to);
    };
    const routing::Router::AllowEdge after = [&](std::uint32_t edge, std::uint32_t to) {
        return to != parking && before(edge, to);
    };

    for (std::size_t i = 0; i < continuations.size(); ++i) {
        const auto& step = continuations[i];
        // Router фильтрует движение на конечный узел ребра. Старт нужно
        // проверить отдельно, в том числе для шага из одного узла.
        if (occupied.contains(step.from) || occupied.contains(step.goal)) continue;
        const std::span target(&step.goal, 1);
        if (step.from != parking && step.goal != parking && router.route(step.from, target, after))
            continue;
        // Ранее недоступный путь не был перекрыт этой стоянкой.
        if (router.route(step.from, target, before)) return i;
    }

    return std::nullopt;
}

} // namespace traffic
