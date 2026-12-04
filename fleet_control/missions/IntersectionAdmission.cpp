#include "missions/MissionRunner.hpp"

#include "fleet/Availability.hpp"
#include "traffic/ParkingExit.hpp"

#include <algorithm>
#include <format>
#include <utility>
#include <spdlog/spdlog.h>

std::optional<std::vector<traffic::IntersectionDependency>> MissionRunner::intersection_dependencies(
    const Graph& graph, const traffic::GrantWindow& window,
    const GrantCandidate& first, const GrantCandidate& peer,
    const IntersectionProposal& proposal, const WaitingGoals& waiting_goals,
    std::span<const traffic::TrafficOccupant> occupants, std::span<const traffic::ProtectedRoute> held) {
    const auto& route = proposal.route;
    // У многолюдного узла сохраняем штатную очередь. Число проверок
    // выхода ограничено даже при большом числе ожидающих роботов.
    constexpr std::size_t max_waiters = 4;
    std::vector<std::pair<std::size_t, const GrantCandidate*>> candidates;
    for (auto index = proposal.wait_at; index < route.nodes.size(); ++index) {
        const auto node = route.nodes[index];
        const auto later = route.nodes.subspan(index + 1);
        if (std::ranges::find(later, node) != later.end()) continue;
        const auto [begin, end] = waiting_goals.equal_range({graph.map_id, graph.nodes[node].id});
        for (auto it = begin; it != end; ++it) {
            const auto& entry = *it->second;
            if (entry.mission == first.mission || entry.mission == peer.mission ||
                extensions_.contains(entry.mission->id)) continue;
            const auto& progress = entry.plan->progress[entry.step];
            const auto* robot = traffic_availability_->live_status(entry.mission->robot_id, mission_stream_instance_);
            if (!robot || robot->paused() || robot->safety().emergency_stop() != fms::v1::EMERGENCY_STOP_NONE ||
                robot->safety().field_violation() || !stopped_on_node(*robot, graph, progress.last_node_id()) ||
                !recovery_assessment::matches_move(*robot, entry.mission->id, entry.step, progress)) continue;
            if (candidates.size() == max_waiters) return std::nullopt;
            candidates.emplace_back(index, &entry);
        }
    }

    std::vector<traffic::IntersectionDependency> dependents;
    if (candidates.empty()) return dependents;
    auto* router = maps_.router(graph.map_id);
    const auto goal = graph.find_node(first.plan->routes[first.step].back());
    if (!router || !goal) return std::nullopt;
    const traffic::ParkingContinuation departure{route.nodes[proposal.wait_at], *goal};
    std::vector<std::uint32_t> parked;
    for (const auto& occupant : occupants) {
        if (occupant.map != graph.map_id || !occupant.stationary || occupant.has_mission) continue;
        if (const auto node = graph.find_node(occupant.node)) parked.push_back(*node);
    }
    for (const auto& base : held) {
        if (base.map == graph.map_id && base.version == graph.version && base.terminal_parking && !base.nodes.empty())
            parked.push_back(base.nodes.back());
    }

    for (const auto& [index, entry] : candidates) {
        const auto stop = route.nodes[index];
        // Совпадения узлов мало. Проверяем, закрывает ли остановка третьего
        // робота последний путь из выбранной точки ожидания A.
        if (!traffic::parking_blocks_exit(*router, stop, parked, std::span(&departure, 1))) continue;

        auto wanted = traffic_routes_.at(entry->mission->robot_id);
        const auto& progress = entry->plan->progress[entry->step];
        if (wanted.reached + 1 != wanted.nodes.size() || wanted.nodes.size() != progress.released_nodes())
            continue;
        const auto issued = wanted.edges.size();
        for (const auto& id : std::span(entry->plan->edges[entry->step]).subspan(issued)) {
            const auto edge = graph.edge_index.find(id);
            if (edge == graph.edge_index.end()) return std::nullopt;
            wanted.edges.push_back(edge->second);
            wanted.nodes.push_back(graph.edges[edge->second].to);
        }
        // Оцениваем задержку робота, которому доступен этот путь по фактическим резервам.
        if (!traffic_gate_.check(graph, occupants, held, wanted).granted) continue;

        auto last_shared = index;
        const auto upcoming = std::span(wanted.nodes).subspan(issued + 1);
        for (auto at = index + 1; at < route.nodes.size(); ++at) {
            if (std::ranges::find(upcoming, route.nodes[at]) != upcoming.end()) last_shared = at;
        }
        // При выдаче, заканчивающейся на общем узле, время его освобождения неизвестно.
        if (last_shared == route.edges.size()) return std::nullopt;
        const auto arrival = window.remaining_time(std::span(wanted.edges).subspan(issued), {0, 1.0});
        const auto drive = window.remaining_time(route.edges.first(last_shared + 1), {0, 1.0});
        if (drive >= traffic::kForever - route.to_boundary) return std::nullopt;
        dependents.push_back({arrival, route.to_boundary + drive});
    }
    return dependents;
}

std::optional<traffic::IntersectionOrder> MissionRunner::queue_intersection_first(
    const Graph& graph, const traffic::TimedDetourPlanner& planner,
    const GrantCandidate& first, const GrantCandidate& peer,
    const IntersectionProposal& proposal, const traffic::TrafficPassages& passages,
    const WaitingGoals& waiting_goals, std::span<const traffic::TrafficOccupant> occupants,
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
        // Учитываем выбранный объезд до постановки команд. Исключаем старый
        // хвост уступающего только в точке, которую объезд обходит.
        std::string_view replaced_tail_of;
        if (!proposal.detour.empty()) {
            if (std::ranges::find(proposal.detour, node) != proposal.detour.end()) return false;
            replaced_tail_of = first.mission->robot_id;
        }
        return passages.can_wait(graph.map_id, graph.nodes[node].id, mission.robot_id, replaced_tail_of);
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
    const auto& window = planner.grant_window;
    const auto order = window.intersection_order(proposal.route, {nodes, edges, to_boundary}, can_clear);
    // Ставим проезд в очередь только для того узла, где сравнили заявки.
    if (!order || order->junction_index != proposal.junction) return std::nullopt;

    if (first.rank.score == peer.rank.score) {
        const auto dependents = intersection_dependencies(
            graph, window, first, peer, proposal, waiting_goals, occupants, held);
        if (!dependents) return std::nullopt;
        const auto waits = window.intersection_wait(proposal.route, *order, proposal.wait_at, to_boundary, *dependents);
        if (waits.keep_order <= waits.give_way) {
            if (!dependents->empty()) {
                spdlog::info("[traffic] crossing wait {}: {} before {} ({} ms first, {} ms giving way, {} dependent)",
                    graph.nodes[proposal.route.nodes[proposal.junction]].id,
                    first.mission->robot_id, mission.robot_id, waits.keep_order, waits.give_way, dependents->size());
            }
            return std::nullopt;
        }
    }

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
