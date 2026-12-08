#include "AssignmentTraffic.hpp"

#include <utility>

namespace traffic {

AssignmentTraffic::AssignmentTraffic(const Graph& graph, std::span<const TrafficOccupant> occupants,
                                     const std::map<std::string, ProtectedRoute>& held,
                                     const DetourTiming* timing)
    : guard_(graph) {
    std::vector<ForecastBase> bases;
    std::vector<std::uint32_t> parked;
    if (timing) {
        bases.reserve(held.size() + occupants.size());
        parked.reserve(occupants.size());
    }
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
        // В прогноз попадает только проверенный остаток защищённого участка.
        if (timing) bases.push_back({id, nodes, edges, timing->observe(base).progress});
    }

    for (const auto& occupant : occupants) {
        if (occupant.map != graph.map_id || !occupant.stationary ||
            robots_.contains(occupant.robot)) continue;

        const auto node = graph.find_node(occupant.node);
        if (!node) continue;
        const auto id = register_robot(occupant.robot);
        if (guard_.begin(id, 1, *node)) {
            valid_ = false;
            return;
        }
        if (timing) {
            parked.push_back(*node);
            bases.push_back({id, std::span(&parked.back(), 1), {}, std::nullopt});
        }
    }
    if (timing) {
        forecast_ = &timing->planner.forecast;
        table_ = forecast_->build(DetourTiming::now, bases, DetourTiming::limits);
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

std::optional<AssignmentTraffic::Assessment> AssignmentTraffic::assess(
    routing::Router& router, std::string_view robot, std::uint32_t from,
    std::span<const std::uint32_t> targets, bool clear_only) const {
    auto path = route(router, robot, from, targets);
    if (!path) return std::nullopt;

    const auto id = robots_.find(robot)->second;
    const auto& resources = guard_.resources();
    const auto free = [&](std::uint32_t edge, std::uint32_t to) {
        const auto lane = guard_.owner(resources.lane_resource(edge));
        const auto node = guard_.owner(resources.node_resource(to));
        return (!lane || *lane == id) && (!node || *node == id);
    };

    bool blocked = false;
    for (std::size_t i = 0; i < path->edges.size(); ++i)
        if (!free(path->edges[i], path->nodes[i + 1])) {
            blocked = true;
            break;
        }
    if (!blocked) {
        const auto seconds = path->seconds;
        return Assessment{std::move(*path), seconds, true};
    }

    std::optional<double> estimate;
    if (!clear_only && table_) {
        if (const auto wait = forecast_->waiting_time(*table_, DetourTiming::now, id, path->edges))
            estimate = path->seconds + *wait / 1'000.0;
    }
    // Сохраняем ту же точку прибытия к станции. Свободный объезд также
    // обходит роботов, которые зависят от освобождения нашего старта.
    const auto goal = path->nodes.back();
    auto detour = router.route(from, std::span(&goal, 1), free);
    if (detour && (!estimate || detour->seconds < *estimate)) {
        const auto seconds = detour->seconds;
        return Assessment{std::move(*detour), seconds, true};
    }
    if (clear_only) return std::nullopt;
    return Assessment{std::move(*path), estimate};
}

RobotId AssignmentTraffic::register_robot(const std::string& robot) {
    return robots_.try_emplace(robot, static_cast<RobotId>(robots_.size())).first->second;
}

}  // namespace traffic
