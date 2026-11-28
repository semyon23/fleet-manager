#include "AssignmentTraffic.hpp"

namespace traffic {

AssignmentTraffic::AssignmentTraffic(const Graph& graph, std::span<const TrafficOccupant> occupants,
                                     const std::map<std::string, ProtectedRoute>& held)
    : guard_(graph) {
    for (const auto& [robot, base] : held) {
        if (base.map != graph.map_id) continue;
        if (base.version != graph.version || base.reached >= base.nodes.size() ||
            base.edges.size() != base.nodes.size() - 1) {
            valid_ = false;
            return;
        }

        const auto id = register_robot(robot);
        const auto nodes = std::span(base.nodes).subspan(base.reached);
        const auto edges = std::span(base.edges).subspan(base.reached);
        if (guard_.begin(id, 1, nodes.front()) || guard_.extend(id, 1, nodes, edges)) {
            valid_ = false;
            return;
        }
    }

    for (const auto& occupant : occupants) {
        if (occupant.map != graph.map_id || !occupant.stationary ||
            robots_.contains(occupant.robot)) continue;

        const auto node = graph.find_node(occupant.node);
        if (node && guard_.begin(register_robot(occupant.robot), 1, *node)) {
            valid_ = false;
            return;
        }
    }
}

void AssignmentTraffic::note_intent(std::string_view robot, const routing::Route& path,
                                    std::size_t released) {
    const auto it = robots_.find(robot);
    if (!valid_ || it == robots_.end() || !released || released >= path.nodes.size() ||
        path.edges.size() != path.nodes.size() - 1) return;

    const auto id = it->second;
    const auto& resources = guard_.resources();
    for (auto i = released; i < path.nodes.size(); ++i) {
        const auto lane = guard_.owner(resources.lane_resource(path.edges[i - 1]));
        const auto node = guard_.owner(resources.node_resource(path.nodes[i]));
        if (lane && *lane != id) {
            waiters_[*lane].push_back(id);
            return;
        }
        if (node && *node != id) {
            waiters_[*node].push_back(id);
            return;
        }
    }
}

std::optional<routing::Route> AssignmentTraffic::route(
    routing::Router& router, std::string_view robot, std::uint32_t from,
    std::span<const std::uint32_t> targets) const {
    const auto it = robots_.find(robot);
    if (!valid_ || it == robots_.end() ||
        guard_.owner(guard_.resources().node_resource(from)) != it->second) return {};

    auto nominal = router.route(from, targets);
    const auto id = it->second;
    if (!nominal || !waiters_.contains(id)) return nominal;

    // Собираем роботов, которые прямо или косвенно ждут освобождения старта.
    std::vector<bool> seen(robots_.size());
    std::vector<RobotId> queue{id};
    seen[id] = true;
    for (std::size_t i = 0; i < queue.size(); ++i) {
        const auto incoming = waiters_.find(queue[i]);
        if (incoming == waiters_.end()) continue;
        for (const auto robot_id : incoming->second) {
            if (seen[robot_id]) continue;
            seen[robot_id] = true;
            queue.push_back(robot_id);
        }
    }

    const auto allowed = [&](std::uint32_t edge, std::uint32_t to) {
        const auto& resources = guard_.resources();
        const auto excludes = [&](std::optional<RobotId> owner) {
            return owner && *owner != id && seen[*owner];
        };
        return !excludes(guard_.owner(resources.lane_resource(edge))) &&
               !excludes(guard_.owner(resources.node_resource(to)));
    };

    for (std::size_t i = 0; i < nominal->edges.size(); ++i) {
        if (!allowed(nominal->edges[i], nominal->nodes[i + 1])) {
            // Сохраняем площадку прибытия для последующих шагов миссии.
            const auto destination = nominal->nodes.back();
            return router.route(from, std::span(&destination, 1), allowed);
        }
    }
    return nominal;
}

RobotId AssignmentTraffic::register_robot(const std::string& robot) {
    return robots_.try_emplace(robot, static_cast<RobotId>(robots_.size())).first->second;
}

}  // namespace traffic