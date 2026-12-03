#include "missions/MissionRunner.hpp"

#include "traffic/ParkingExit.hpp"

#include <algorithm>
#include <format>
#include <utility>
#include <spdlog/spdlog.h>

std::size_t MissionRunner::next_moving_step(const Plan& plan, std::size_t step) {
    auto next = step + 1;
    // Между двумя движениями могут быть действия на одном узле.
    while (next < plan.routes.size() && plan.routes[next].size() == 1) ++next;
    return next;
}

bool MissionRunner::reaches_step_end(const Plan& plan, std::size_t step, const traffic::ProtectedRoute& base,
                                     const fms::dispatch::v1::ExtendMissionRequest* extension) {
    if (step >= plan.routes.size() || plan.routes[step].empty() || base.nodes.empty()) return false;
    auto total = plan.routes[step].size();
    if (extension && extension->has_replace_tail() && extension->move_node_id() == std::format("s{}", step)) {
        const auto& tail = extension->replace_tail();
        total = static_cast<std::size_t>(tail.from_index()) + 1 + tail.nodes_size();
    }
    return base.nodes.size() == total;
}

bool MissionRunner::parking_admitted(const Mission& mission, Plan& plan, std::size_t step,
                                    const fms::dispatch::v1::ExtendMissionRequest& request,
                                    const traffic::ProtectedRoute& base) {
    if (!reaches_step_end(plan, step, base, &request)) return true;
    const auto* graph = maps_.find(mission.map_id);
    auto* router = maps_.router(mission.map_id);
    if (!graph || !router || base.map != graph->map_id || base.version != graph->version) return false;

    const auto deny = [&](std::string reason) {
        if (reason != plan.parking_wait_reason) {
            spdlog::info("[traffic] mission {}: {}", mission.id, reason);
            plan.parking_wait_reason = std::move(reason);
        }
        return false;
    };

    std::vector<std::uint32_t> parked;
    for (const auto& occupant : traffic_availability_->traffic_occupants()) {
        if (occupant.robot == mission.robot_id || occupant.map != graph->map_id ||
            !occupant.stationary || occupant.has_mission) continue;
        if (const auto node = graph->find_node(occupant.node)) parked.push_back(*node);
    }
    std::vector<std::uint32_t> reserved_parking;
    for (const auto& [robot, route] : traffic_routes_) {
        if (robot != mission.robot_id && route.map == graph->map_id && route.version == graph->version &&
            route.terminal_parking && !route.nodes.empty()) reserved_parking.push_back(route.nodes.back());
    }

    const auto position = base.nodes.back();
    const auto next = next_moving_step(plan, step);
    if (next != plan.routes.size()) {
        // Пока будущая стоянка только зарезервирована, не выдаём прибытие
        // к новому шагу, если этот резерв отрезает доступный сейчас выезд.
        if (plan.routes[next].empty()) return false;
        const auto goal = graph->find_node(plan.routes[next].back());
        if (!goal) return false;
        // Общую цель несколько роботов занимают по очереди через обычный допуск.
        std::erase(parked, *goal);
        std::erase(reserved_parking, *goal);
        const traffic::ParkingContinuation departure{position, *goal};
        if (!reserved_parking.empty() && traffic::parking_exit_available(*router, departure, parked)) {
            parked.insert(parked.end(), reserved_parking.begin(), reserved_parking.end());
            if (!traffic::parking_exit_available(*router, departure, parked))
                return deny(std::format("arrival at {} waits for exit to {}", graph->nodes[position].id,
                                        graph->nodes[*goal].id));
        }
    } else {
        parked.insert(parked.end(), reserved_parking.begin(), reserved_parking.end());
        std::vector<traffic::ParkingContinuation> continuations;
        std::vector<const Mission*> owners;
        for (const auto* peer : missions_.active()) {
            if (peer->robot_id == mission.robot_id || peer->map_id != graph->map_id ||
                (peer->state != "RUNNING" && peer->state != "PAUSED" && peer->state != "ASSIGNED"))
                continue;
            const auto planned = plans_.find(peer->id);
            const auto held = traffic_routes_.find(peer->robot_id);
            if (planned == plans_.end() || held == traffic_routes_.end()) continue;
            const auto& other_plan = planned->second;
            const auto& other_base = held->second;
            const auto other_step = static_cast<std::size_t>(peer->current_step.value_or(0));
            if (other_plan.traffic_version != graph->version || other_base.map != graph->map_id ||
                other_base.version != graph->version || other_base.nodes.empty() ||
                other_base.key != std::format("{}/{}/s{}", peer->id, journal_attempt(peer->id), other_step))
                continue;

            const auto pending = extensions_.find(peer->id);
            const auto* command = pending == extensions_.end() ? nullptr : &pending->second.request();
            const auto target_step = reaches_step_end(other_plan, other_step, other_base, command)
                ? next_moving_step(other_plan, other_step) : other_step;
            // Защищаем выезд с границы шага, включая уже разрешённое прибытие
            // к ней. Самый первый шаг с ещё не выданной целью сюда не входит.
            if (target_step == 0 || target_step >= other_plan.routes.size() ||
                other_plan.routes[target_step].empty()) continue;
            const auto goal = graph->find_node(other_plan.routes[target_step].back());
            if (!goal || *goal == position || *goal == other_base.nodes.back()) continue;
            continuations.push_back({other_base.nodes.back(), *goal});
            owners.push_back(peer);
        }
        if (const auto blocked = traffic::parking_blocks_exit(*router, position, parked, continuations)) {
            const auto& continuation = continuations[*blocked];
            return deny(std::format("parking at {} would close the exit from {} to {} for mission {}",
                graph->nodes[position].id, graph->nodes[continuation.from].id,
                graph->nodes[continuation.goal].id, owners[*blocked]->id));
        }
    }

    plan.parking_wait_reason.clear();
    return true;
}
