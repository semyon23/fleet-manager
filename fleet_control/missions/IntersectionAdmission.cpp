#include "missions/MissionRunner.hpp"

#include <algorithm>
#include <format>
#include <utility>

std::optional<traffic::IntersectionOrder> MissionRunner::queue_intersection_first(
    const Graph& graph, const traffic::TimedDetourPlanner& planner,
    const GrantCandidate& first, const GrantCandidate& peer,
    const traffic::IntersectionApproach& proposed, std::size_t junction_index,
    std::span<const std::uint32_t> selected_route,
    const TrafficPassages& passages, std::span<const traffic::TrafficOccupant> occupants,
    std::span<const traffic::ProtectedRoute> held, std::int64_t now) {
    const auto started = traffic::GrantClock::now();
    const auto& mission = *peer.mission;
    auto& plan = *peer.plan;
    const auto& base = traffic_routes_.at(mission.robot_id);
    if (extensions_.contains(mission.id) || plan.status_instance != mission_stream_instance_ ||
        plan.traffic_version != graph.version || base.map != graph.map_id || base.version != graph.version ||
        base.nodes.empty()) return std::nullopt;

    traffic::Time to_boundary = 0;
    if (base.reached < base.edges.size()) {
        // Смотрим только на подтверждённое движение по уже выданному участку.
        const auto motion = detour_observation(graph, base, planner.forecast, now).progress;
        if (!motion || motion->confirmed_edges != base.edges.size() - base.reached) return std::nullopt;
        to_boundary = planner.grant_window.remaining_time(std::span(base.edges).subspan(base.reached), *motion);
        if (to_boundary > 15'000) return std::nullopt;
    } else if (!at_tail_boundary(mission, plan, peer.step, graph)) {
        return std::nullopt;
    }

    const auto total = plan.routes.at(peer.step).size();
    const auto issued = base.nodes.size();
    if (issued >= total) return std::nullopt;
    const auto lookahead = std::min(total - issued, traffic::GrantWindow::intersection_lookahead);
    const auto& route_edges = plan.edges.at(peer.step);
    std::vector<std::uint32_t> nodes{base.nodes.back()};
    std::vector<std::uint32_t> edges;
    for (std::size_t i = 0; i < lookahead; ++i) {
        const auto edge = graph.edge_index.find(route_edges.at(issued + i - 1));
        if (edge == graph.edge_index.end()) return std::nullopt;
        edges.push_back(edge->second);
        nodes.push_back(graph.edges[edge->second].to);
    }

    const auto can_wait = [&](std::uint32_t node) {
        const auto& id = graph.nodes[node].id;
        if (waiting_node_allowed(passages, mission, id)) return true;
        const auto use = passages.at(graph.map_id).find(id);
        if (use->second != first.mission->robot_id || std::ranges::find(selected_route, node) != selected_route.end())
            return false;
        // Если текущий выбор увёл первого робота на объезд, его прежний
        // маршрут не должен запрещать остановку. Будущие шаги учитываем.
        for (auto step = first.step + 1; step < first.plan->routes.size(); ++step) {
            const auto& future = first.plan->routes[step];
            if (std::ranges::find(future, id) != future.end()) return false;
        }
        return true;
    };

    traffic::ProtectedRoute granted;
    const auto can_clear = [&](std::size_t stop) {
        const auto node = nodes[stop];
        const bool finishes_step = issued + stop == total;
        if (!finishes_step && (planner.grant_window.inside_corridor(node) || !can_wait(node))) return false;
        if (!stop_admitted(mission, plan, peer.step, node, finishes_step, false)) return false;

        // Прогноз задаёт порядок. В проверку входят все реальные резервы,
        // включая участок от текущей границы до выхода за перекрёсток.
        auto wanted = base;
        wanted.nodes.insert(wanted.nodes.end(), nodes.begin() + 1, nodes.begin() + stop + 1);
        wanted.edges.insert(wanted.edges.end(), edges.begin(), edges.begin() + stop);
        if (!traffic_gate_.check(graph, occupants, held, wanted).granted) return false;
        granted = std::move(wanted);
        return true;
    };
    const auto order = planner.grant_window.intersection_order(proposed, {nodes, edges, to_boundary}, can_clear);
    // Ставим проезд в очередь только для того узла, где сравнили заявки.
    if (!order || order->junction_index != junction_index) return std::nullopt;

    const auto& progress = plan.progress[peer.step];
    fms::dispatch::v1::ExtendMissionRequest request;
    request.set_mission_id(mission.id);
    request.set_move_node_id(std::format("s{}", peer.step));
    request.set_revision(progress.revision() + 1);
    request.set_released_nodes(static_cast<std::uint32_t>(granted.nodes.size()));
    const auto decision = traffic::grant_decision(traffic::GrantKind::Extension, started, peer.rank.wait_ms,
                                                  peer.step_attempt, plan.grant_block.sample());
    if (!queue_extension(request, std::move(granted), decision)) return std::nullopt;
    return order;
}
