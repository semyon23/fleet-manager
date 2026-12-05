#include "Deadlock.hpp"

#include "traffic/TrafficCoordinator.hpp"

#include <algorithm>
#include <map>

namespace traffic {

std::vector<std::vector<std::size_t>> waiting_cycles(std::span<const TrafficDependency> waits) {
    const auto end = waits.size();
    std::map<std::string_view, std::size_t> index;
    for (std::size_t i = 0; i < end; ++i) index.emplace(waits[i].robot, i);

    std::vector<std::vector<std::size_t>> cycles;
    std::vector<std::size_t> visited(end, end);
    for (std::size_t start = 0; start < end; ++start) {
        std::vector<std::size_t> chain;
        auto current = start;
        while (current != end && visited[current] == end) {
            visited[current] = start;
            chain.push_back(current);
            const auto next = index.find(waits[current].blocker);
            current = next == index.end() ? end : next->second;
        }
        if (current == end || visited[current] != start) continue;
        const auto first = std::ranges::find(chain, current);
        if (chain.end() - first > 1) cycles.emplace_back(first, chain.end());
    }
    return cycles;
}

std::optional<DeadlockMove> plan_deadlock_move(
    const Graph& graph, double speed, const FixedRouteGate& gate,
    std::span<const TrafficOccupant> occupants, std::span<const ProtectedRoute> held,
    const std::array<DeadlockRequest, 2>& pair) {
    constexpr Time now = 300'000; // Оставляем место для накопленного ожидания.
    constexpr Time window = 300'000;
    std::array<CoordinationRequest, 2> requests;
    for (std::size_t i = 0; i < pair.size(); ++i) {
        const auto& request = pair[i];
        const auto& base = request.base;
        if (base.map != graph.map_id || base.version != graph.version ||
            base.reached + 1 != base.nodes.size() || base.reached != base.edges.size())
            return std::nullopt;
        requests[i] = {static_cast<RobotId>(i), base.nodes.back(), {request.goal},
                       request.priority, now - static_cast<Time>(
                           std::min(request.wait_ms, static_cast<std::uint64_t>(now))), now + window};
    }

    ReservationTable table{ResourceMap{graph}};
    const auto& resources = table.resources();
    RobotId other = 2;
    // У чужих роботов учитываем фактический остаток base или их стоянку.
    // Прогноз освобождения этих ресурсов для разъезда не используем.
    for (const auto& occupant : occupants) {
        if (occupant.map.empty()) return std::nullopt;
        if (occupant.map != graph.map_id) continue;
        if (occupant.robot == pair[0].base.robot || occupant.robot == pair[1].base.robot) continue;

        const auto base = std::ranges::find(held, occupant.robot, &ProtectedRoute::robot);
        std::vector<TimedReservation> reserved;
        const auto hold = [&](ResourceId resource) { reserved.push_back({resource, {now, kForever}}); };
        if (base != held.end()) {
            if (base->map != graph.map_id || base->version != graph.version) return std::nullopt;
            for (auto node : std::span(base->nodes).subspan(base->reached)) hold(resources.node_resource(node));
            for (auto edge : std::span(base->edges).subspan(base->reached)) hold(resources.lane_resource(edge));
        } else {
            const auto node = graph.find_node(occupant.node);
            if (!occupant.stationary || occupant.has_mission || !node) return std::nullopt;
            hold(resources.node_resource(*node));
        }
        if (table.try_replace(other++, reserved)) return std::nullopt;
    }

    constexpr std::size_t max_expansions = 4'000;
    const TrafficCoordinator coordinator(graph, speed);
    const auto result = coordinator.replan(table, now, requests, {.max_expansions = max_expansions});
    if (result.status != CoordinationStatus::Accepted) return std::nullopt;

    if (pair[0].next_goal || pair[1].next_goal) {
        // После прибытия обоих их цели считаются занятыми. Проверяем, что
        // из промежуточной цели есть путь к следующему шагу и в этом снимке.
        Time settled = now;
        for (const auto& plan : result.plans)
            settled = std::max(settled, plan.path.visits.back().arrival);

        const SippPlanner planner(graph, speed);
        auto budget = max_expansions - result.expanded;
        for (const auto& plan : result.plans) {
            const auto& request = pair[plan.robot];
            if (!request.next_goal) continue;
            if (budget == 0) return std::nullopt;
            const auto exit = planner.search(table, {plan.robot, request.goal, {*request.next_goal},
                                                     settled, settled + window, budget});
            if (exit.status != SippStatus::Found) return std::nullopt;
            budget -= exit.expanded;
        }
    }

    for (const auto& plan : result.plans) {
        const auto& path = plan.path;
        if (path.edges.empty() || path.visits.front().departure != now) continue;
        const auto& request = pair[plan.robot];
        std::size_t count = 1;
        while (count < path.edges.size() && path.visits[count].arrival == path.visits[count].departure) ++count;
        if (count < path.edges.size() && !request.can_wait(path.visits[count].node)) continue;

        DeadlockMove move{plan.robot, {}, count};
        move.route.edges = path.edges;
        for (const auto& visit : path.visits) move.route.nodes.push_back(visit.node);

        auto proposed = request.base;
        proposed.nodes.insert(proposed.nodes.end(), move.route.nodes.begin() + 1,
                              move.route.nodes.begin() + count + 1);
        proposed.edges.insert(proposed.edges.end(), move.route.edges.begin(), move.route.edges.begin() + count);
        // SIPP даёт порядок. Выдачу разрешают только фактические резервы.
        if (gate.check(graph, occupants, held, proposed).granted) return move;
    }
    return std::nullopt;
}

} // namespace traffic
