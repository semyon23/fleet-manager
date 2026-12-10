#include "ParkingExit.hpp"
#include "traffic/FixedRouteGate.hpp"

#include <algorithm>
#include <unordered_set>
#include <utility>
#include <vector>

namespace traffic {

bool parking_exit_available(routing::Router& router, const ParkingContinuation& step,
                            std::span<const std::uint32_t> parked) {
    const std::unordered_set<std::uint32_t> occupied(parked.begin(), parked.end());
    if (occupied.contains(step.from) || occupied.contains(step.goal)) return false;
    return router.route(step.from, std::span(&step.goal, 1),
        [&](std::uint32_t, std::uint32_t to) { return !occupied.contains(to); }).has_value();
}

bool service_departure_clear(const Graph& graph, std::uint32_t stop, std::uint32_t access,
                             std::span<const std::string> departure, std::span<const std::uint32_t> occupied) {
    if (departure.size() < 3 || departure.front() != graph.nodes.at(stop).id ||
        departure[1] != graph.nodes.at(access).id) return false;

    // Подъезд нужен следующему роботу только после выезда за него.
    for (const auto& id : departure.subspan(2)) {
        if (id == departure[0] || id == departure[1]) return false;
    }
    const std::unordered_set<std::uint32_t> blocked(occupied.begin(), occupied.end());
    return std::ranges::all_of(departure, [&](const auto& id) {
        const auto node = graph.find_node(id);
        return node && !blocked.contains(*node);
    });
}

std::optional<routing::Route> service_departure_route(
    const Graph& graph, routing::Router& router, const ProtectedRoute& planned,
    std::optional<std::uint32_t> access, std::span<const TrafficOccupant> occupants,
    const std::map<std::string, ProtectedRoute>& held, bool allow_detour) {
    if (planned.nodes.size() < 2 || planned.reached != 0 ||
        planned.map != graph.map_id || planned.version != graph.version) return {};
    const auto stop = planned.nodes.front();
    const auto goal = planned.nodes.back();
    // У кармана нужно освободить точку вместе с её единственным подъездом.
    if (goal == stop || access == goal) return {};

    std::vector<ProtectedRoute> projected;
    projected.reserve(held.size() + 1);
    for (const auto& [robot, route] : held) {
        if (robot == planned.robot || route.map != graph.map_id) continue;
        if (route.version != graph.version || route.reached >= route.nodes.size()) return {};
        projected.push_back(route);
    }
    // Собственный подъезд к этому моменту пройден. Соседи держат свои base.
    projected.push_back({planned.robot, planned.key, graph.map_id, graph.version, {stop}, {}, 0});

    // Штатный допуск проверит занятые узлы, проезды и габариты.
    // Для въезда в общую точку нужен путь целиком до цели продолжения.
    auto result = FixedRouteGate{}.plan_extension(graph, occupants, projected, planned,
        [](std::uint32_t) { return false; }, allow_detour ? &router : nullptr);
    if (!result.granted) return {};
    const auto& nodes = result.detour ? result.detour->nodes : planned.nodes;
    if (result.released_nodes != nodes.size()) return {};
    if (access && (nodes.size() < 3 || nodes[1] != *access ||
        std::ranges::any_of(std::span(nodes).subspan(2), [&](auto node) {
            return node == stop || node == *access;
        }))) return {};

    if (result.detour) return std::move(result.detour);
    return routing::Route{planned.nodes, planned.edges, router.path_seconds(planned.edges)};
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
        // Очередь ждёт освобождения своей цели. Стоянка на другом узле
        // по-прежнему проверяется как возможная блокировка маршрута.
        if (step.waits_for_goal && step.goal == parking) continue;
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
