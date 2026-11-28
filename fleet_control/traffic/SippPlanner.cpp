#include "SippPlanner.hpp"
#include "TravelTime.hpp"
#include <algorithm>
#include <cmath>
#include <compare>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace traffic {

namespace {

constexpr auto kNoState = std::numeric_limits<std::size_t>::max();

// Самый ранний выезд в заданный безопасный интервал следующего узла.
std::optional<Time> earliest_departure(
    Time arrival, Interval source, Interval target, Time duration,
    const std::vector<Interval>& lanes, Time latest_arrival) {

    const Time earliest = std::max(
        arrival, target.begin > duration ? target.begin - duration : Time{0});

    for (const Interval& lane : lanes) {
        if (lane.end <= earliest) continue;
        const Time departure = std::max(earliest, lane.begin);

        // departure < source.end: узел занят до departure + 1.
        // Вычитание перед сложением защищает от переполнения.
        if (departure >= source.end || departure > latest_arrival ||
            duration > latest_arrival - departure) {
            return std::nullopt;
        }
        const Time next_arrival = departure + duration;
        if (next_arrival >= target.end) return std::nullopt;
        if (next_arrival <= lane.end) return departure;
    }
    return std::nullopt;
}

struct State {
    std::uint32_t node;
    Interval safe;
    Time arrival = kForever;
    std::size_t parent = kNoState;
    std::uint32_t edge = 0;
    Time departure = 0;  // выезд из parent
};

// Одинаковые границы резервов для одиночного и совместного поиска.
void reserve_path(const ResourceMap& resources, SippResult& path) {
    for (std::size_t i = 0; i < path.visits.size(); ++i) {
        const auto& visit = path.visits[i];
        const bool final = i == path.edges.size();
        path.reservations.push_back({
            resources.node_resource(visit.node),
            {visit.arrival, final ? kForever : visit.departure + 1}
        });
        if (!final) {
            path.reservations.push_back({
                resources.lane_resource(path.edges[i]),
                {visit.departure, path.visits[i + 1].arrival}
            });
        }
    }
}

void check_search_input(const ResourceMap& resources, const ReservationTable& table,
                        Time start_time, std::size_t max_expansions) {
    if (table.resources().map_id() != resources.map_id() ||
        table.resources().version() != resources.version() ||
        table.resources().size() != resources.size()) {
        throw std::invalid_argument("SIPP graph and reservation map differ");
    }
    if (start_time < 0 || start_time == kForever || max_expansions == 0) {
        throw std::invalid_argument("invalid SIPP request");
    }
}

void check_target(const SippPairTarget& target, Time start_time, std::size_t node_count) {
    if (target.latest_arrival < start_time || target.latest_arrival == kForever ||
        target.goals.empty()) {
        throw std::invalid_argument("invalid SIPP request");
    }
    if (target.from >= node_count) {
        throw std::out_of_range("SIPP start is outside graph");
    }
    for (auto goal : target.goals) {
        if (goal >= node_count) throw std::out_of_range("SIPP goal is outside graph");
    }
}

struct Position {
    std::uint32_t node;
    std::size_t window;
    auto operator<=>(const Position&) const = default;
};

struct PairState {
    std::array<Position, 2> positions;
    Time arrival;
    std::size_t parent = kNoState;
    std::size_t moved = 0;
    std::uint32_t edge = 0;
    Time departure = 0;
};

}  // namespace

struct SippPlanner::Impl {
    struct Arc {
        std::uint32_t to;
        std::uint32_t edge;
        ResourceId lane;
        Time duration;
    };

    ResourceMap resources;
    std::size_t node_count;
    std::vector<std::size_t> offsets;
    std::vector<Arc> arcs;

    explicit Impl(const Graph& graph)
        : resources(graph), node_count(graph.nodes.size()) {}
};

SippPlanner::SippPlanner(const Graph& graph, double default_speed)
    : impl_(std::make_unique<Impl>(graph)) {
    if (!std::isfinite(default_speed) || default_speed <= 0) {
        throw std::invalid_argument("SIPP default speed must be finite and positive");
    }
    if (graph.edges.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error("too many SIPP edges");
    }
    Impl& s = *impl_;
    s.offsets.assign(s.node_count + 1, 0);
    for (const auto& edge : graph.edges) ++s.offsets[edge.from + 1];
    std::partial_sum(s.offsets.begin(), s.offsets.end(), s.offsets.begin());

    s.arcs.resize(graph.edges.size());
    auto next = s.offsets;
    for (std::size_t i = 0; i < graph.edges.size(); ++i) {
        const auto& edge = graph.edges[i];
        const auto index = static_cast<std::uint32_t>(i);
        s.arcs[next[edge.from]++] = {
            edge.to, index, s.resources.lane_resource(index),
            travel_time(edge, default_speed)
        };
    }
}

SippPlanner::~SippPlanner() = default;
SippPlanner::SippPlanner(SippPlanner&&) noexcept = default;
SippPlanner& SippPlanner::operator=(SippPlanner&&) noexcept = default;

SippResult SippPlanner::search(
    const ReservationTable& table, const SippRequest& request) const {

    const Impl& s = *impl_;
    check_search_input(s.resources, table, request.start_time, request.max_expansions);
    check_target({request.from, request.goals, request.latest_arrival},
                 request.start_time, s.node_count);

    const std::unordered_set<std::uint32_t> goals(
        request.goals.begin(), request.goals.end());
    std::vector<State> states;
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> nodes;
    std::unordered_map<ResourceId, std::vector<Interval>> lanes;

    // Безопасные интервалы запрашиваем только для затронутых узлов.
    auto node_states = [&](std::uint32_t node) -> const std::vector<std::size_t>& {
        auto [entry, inserted] = nodes.try_emplace(node);
        if (inserted) {
            auto safe = table.safe_intervals(
                s.resources.node_resource(node),
                {request.start_time, kForever}, request.robot);
            for (const Interval& interval : safe) {
                if (interval.begin > request.latest_arrival) break;
                entry->second.push_back(states.size());
                states.push_back(State{node, interval});
            }
        }
        return entry->second;
    };

    using Item = std::pair<Time, std::size_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
    SippResult result;

    for (std::size_t id : node_states(request.from)) {
        if (states[id].safe.begin <= request.start_time &&
            request.start_time < states[id].safe.end) {
            states[id].arrival = request.start_time;
            open.emplace(request.start_time, id);
            break;
        }
    }
    if (open.empty()) {
        result.status = SippStatus::StartBlocked;
        return result;
    }

    while (!open.empty()) {
        const auto [arrival, id] = open.top();
        open.pop();
        if (arrival != states[id].arrival) continue;
        if (result.expanded >= request.max_expansions) {
            result.status = SippStatus::ExpansionLimit;
            return result;
        }
        ++result.expanded;

        // Копия: добавление следующих состояний может переместить states.
        const State current = states[id];
        if (goals.contains(current.node) && current.safe.end == kForever) {
            result.status = SippStatus::Found;
            std::vector<std::size_t> path;
            for (auto at = id; at != kNoState; at = states[at].parent) path.push_back(at);
            std::reverse(path.begin(), path.end());

            for (std::size_t i = 0; i < path.size(); ++i) {
                const State& visit = states[path[i]];
                const bool last = i + 1 == path.size();
                const Time departure = last ? kForever : states[path[i + 1]].departure;
                result.visits.push_back({visit.node, visit.arrival, departure});
                if (!last) {
                    result.edges.push_back(states[path[i + 1]].edge);
                }
            }
            reserve_path(s.resources, result);
            return result;
        }

        for (auto i = s.offsets[current.node]; i < s.offsets[current.node + 1]; ++i) {
            const auto& arc = s.arcs[i];
            if (arc.duration > request.latest_arrival - current.arrival) continue;

            auto [lane, inserted] = lanes.try_emplace(arc.lane);
            if (inserted) {
                lane->second = table.safe_intervals(
                    arc.lane, {request.start_time, kForever}, request.robot);
            }
            for (std::size_t target : node_states(arc.to)) {
                auto departure = earliest_departure(
                    current.arrival, current.safe, states[target].safe,
                    arc.duration, lane->second, request.latest_arrival);
                if (!departure) continue;
                const Time next_arrival = *departure + arc.duration;
                if (next_arrival >= states[target].arrival) continue;

                states[target].arrival = next_arrival;
                states[target].parent = id;
                states[target].edge = arc.edge;
                states[target].departure = *departure;
                open.emplace(next_arrival, target);
            }
        }
    }
    return result;
}

SippPairResult SippPlanner::search_pair(
    const ReservationTable& table, Time start_time,
    const std::array<SippPairTarget, 2>& targets, std::size_t max_expansions) const {
    const Impl& s = *impl_;
    check_search_input(s.resources, table, start_time, max_expansions);
    for (const auto& target : targets) {
        check_target(target, start_time, s.node_count);
    }

    // Интервалы учитывают сторонних роботов. Позиции этой пары
    // проверяются при каждом переходе между состояниями.
    std::unordered_map<ResourceId, std::vector<Interval>> safe;
    auto windows = [&](ResourceId resource) -> const std::vector<Interval>& {
        auto [entry, inserted] = safe.try_emplace(resource);
        if (inserted) {
            entry->second = table.safe_intervals(resource, {start_time, kForever});
        }
        return entry->second;
    };
    auto node_windows = [&](std::uint32_t node) -> const std::vector<Interval>& {
        return windows(s.resources.node_resource(node));
    };

    SippPairResult result;
    PairState initial{{Position{targets[0].from, 0}, Position{targets[1].from, 0}},
                      start_time};
    if (targets[0].from == targets[1].from) {
        result.status = SippStatus::StartBlocked;
        return result;
    }
    for (const auto& p : initial.positions) {
        const auto& intervals = node_windows(p.node);
        if (intervals.empty() || intervals.front().begin != start_time) {
            result.status = SippStatus::StartBlocked;
            return result;
        }
    }

    using Item = std::pair<Time, std::size_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
    std::map<std::array<Position, 2>, std::size_t> ids;
    std::vector<PairState> states;
    auto enqueue = [&](const PairState& state) {
        const auto [entry, inserted] = ids.try_emplace(state.positions, states.size());
        const auto id = entry->second;
        if (inserted) {
            states.push_back(state);
        } else if (state.arrival < states[id].arrival) {
            states[id] = state;
        } else {
            // При тех же двух интервалах более раннее состояние
            // может дождаться любого допустимого выезда из позднего.
            return;
        }
        open.emplace(state.arrival, id);
    };
    enqueue(initial);

    while (!open.empty()) {
        const auto [arrival, id] = open.top();
        open.pop();
        // Дальнейшее добавление состояний может переместить states.
        const auto current = states[id];
        if (arrival != current.arrival) continue;
        if (result.expanded == max_expansions) {
            result.status = SippStatus::ExpansionLimit;
            return result;
        }
        ++result.expanded;

        const std::array intervals{
            node_windows(current.positions[0].node)[current.positions[0].window],
            node_windows(current.positions[1].node)[current.positions[1].window]
        };
        auto at_goal = [&](std::size_t robot) {
            const auto goals = targets[robot].goals;
            return intervals[robot].end == kForever &&
                   std::ranges::find(goals, current.positions[robot].node) != goals.end();
        };
        if (at_goal(0) && at_goal(1)) {
            std::vector<std::size_t> moves;
            for (auto at = id; states[at].parent != kNoState; at = states[at].parent) {
                moves.push_back(at);
            }
            std::reverse(moves.begin(), moves.end());
            for (std::size_t robot = 0; robot < targets.size(); ++robot) {
                result.paths[robot].visits.push_back({targets[robot].from, start_time, kForever});
            }
            for (auto at : moves) {
                const auto& move = states[at];
                auto& path = result.paths[move.moved];
                path.visits.back().departure = move.departure;
                path.edges.push_back(move.edge);
                path.visits.push_back({
                    move.positions[move.moved].node, move.arrival, kForever
                });
            }
            for (auto& path : result.paths) {
                path.status = SippStatus::Found;
                reserve_path(s.resources, path);
            }
            result.status = SippStatus::Found;
            return result;
        }

        // Второй робот ждёт на своём узле до конца проезда. Первый
        // может поехать в промежуточный узел, чтобы освободить путь.
        for (std::size_t robot = 0; robot < targets.size(); ++robot) {
            const auto peer = 1 - robot;
            const auto from = current.positions[robot].node;
            const Time latest = std::min(targets[robot].latest_arrival, intervals[peer].end - 1);
            for (auto i = s.offsets[from]; i < s.offsets[from + 1]; ++i) {
                const auto& arc = s.arcs[i];
                if (arc.to == current.positions[peer].node ||
                    arc.duration > latest - arrival) continue;
                const auto& stops = node_windows(arc.to);
                const auto& lanes = windows(arc.lane);
                for (std::size_t next = 0; next < stops.size(); ++next) {
                    if (stops[next].begin > latest) break;
                    const auto departure = earliest_departure(
                        arrival, intervals[robot], stops[next], arc.duration, lanes, latest);
                    if (!departure) continue;
                    PairState state{current.positions, *departure + arc.duration,
                                    id, robot, arc.edge, *departure};
                    state.positions[robot] = {arc.to, next};
                    enqueue(state);
                }
            }
        }
    }
    return result;
}

}  // namespace traffic
