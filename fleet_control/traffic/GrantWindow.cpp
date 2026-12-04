#include "GrantWindow.hpp"
#include "TravelTime.hpp"

#include <algorithm>
#include <cmath>
#include <ranges>
#include <stdexcept>

namespace traffic {

GrantWindow::GrantWindow(const Graph& graph, double default_speed)
    : outgoing_(graph.nodes.size()), corridor_nodes_(graph.nodes.size()) {
    durations_.reserve(graph.edges.size());
    for (const auto& edge : graph.edges) {
        durations_.push_back(travel_time(edge, default_speed));
        outgoing_.at(edge.from).push_back(edge.to);
    }
    // Несколько параллельных рёбер к одному соседу считаются одним выездом.
    for (auto& neighbors : outgoing_) {
        std::ranges::sort(neighbors);
        neighbors.erase(std::unique(neighbors.begin(), neighbors.end()), neighbors.end());
    }
    // Считаем один раз на версию карты, чтобы каждый допуск смотрел готовый признак.
    for (std::uint32_t node = 0; node < outgoing_.size(); ++node) {
        const auto& neighbors = outgoing_[node];
        corridor_nodes_[node] = neighbors.size() == 2 &&
            std::ranges::all_of(neighbors, [&](auto peer) {
                return std::ranges::binary_search(outgoing_.at(peer), node);
            });
    }
}

bool GrantWindow::inside_corridor(std::uint32_t node) const {
    return corridor_nodes_.at(node);
}

Time GrantWindow::remaining_time(std::span<const std::uint32_t> edges,
                                const ForecastProgress& progress) const {
    if (edges.empty()) return 0;
    if (!(progress.remaining_fraction >= 0.0 && progress.remaining_fraction <= 1.0) ||
        progress.incoming_remaining < 0) {
        throw std::invalid_argument("invalid grant window progress");
    }

    // Учитываем геометрию первого ребра. За счёт этого не ждём следующего lastNodeId,
    // чтобы начать продление внутри длинного проезда.
    long double remaining = progress.incoming_remaining + std::ceil(
        static_cast<long double>(durations_.at(edges.front())) * progress.remaining_fraction);
    for (const auto edge : edges.subspan(1)) remaining += durations_.at(edge);
    return remaining < static_cast<long double>(kForever) ? static_cast<Time>(remaining) : kForever;
}

std::optional<IntersectionOrder> GrantWindow::intersection_order(
    const IntersectionApproach& first, const IntersectionApproach& other,
    const std::function<bool(std::size_t)>& can_clear) const {
    const auto valid = [](const IntersectionApproach& route) {
        return route.nodes.size() == route.edges.size() + 1 &&
            !route.edges.empty() && route.edges.size() <= intersection_lookahead && route.to_boundary >= 0;
    };
    if (!valid(first) || !valid(other)) return std::nullopt;

    const auto shared = std::ranges::find_first_of(first.nodes, other.nodes);
    if (shared == first.nodes.end() || shared == first.nodes.begin() || outgoing_.at(*shared).size() < 3 ||
        std::ranges::find_first_of(std::ranges::subrange(shared + 1, first.nodes.end()), other.nodes) !=
            first.nodes.end()) return std::nullopt;
    const auto junction = std::ranges::find(other.nodes, *shared);
    if (junction == other.nodes.begin() || std::find(junction + 1, other.nodes.end(), *junction) != other.nodes.end())
        return std::nullopt;

    constexpr Time horizon = 45'000;
    constexpr Time margin = 3'000;
    constexpr ForecastProgress full_edge{0, 1.0};
    const auto junction_index = static_cast<std::size_t>(shared - first.nodes.begin());
    const auto entry = remaining_time(first.edges.first(junction_index), full_edge);
    if (first.to_boundary > horizon || entry > horizon - first.to_boundary) return std::nullopt;
    const auto arrival = first.to_boundary + entry;
    if (arrival < margin || other.to_boundary > arrival - margin) return std::nullopt;
    const auto budget = arrival - margin - other.to_boundary;

    // Дойти до перекрёстка мало. Робот должен успеть добраться до точки за ним.
    for (auto index = static_cast<std::size_t>(junction - other.nodes.begin()) + 1;
         index < other.nodes.size(); ++index) {
        const auto drive = remaining_time(other.edges.first(index), full_edge);
        if (drive > budget) break;
        if (can_clear(index)) return IntersectionOrder{junction_index, index, arrival, other.to_boundary + drive};
    }
    return std::nullopt;
}

IntersectionWait GrantWindow::intersection_wait(
    const IntersectionApproach& first, const IntersectionOrder& order,
    std::size_t wait_at, Time other_to_boundary,
    std::span<const IntersectionDependency> dependents) const {
    if (wait_at >= order.junction_index || order.junction_index > first.edges.size())
        throw std::invalid_argument("invalid intersection wait position");

    const auto add = [](Time a, Time b) {
        return b >= kForever - a ? kForever : a + b;
    };
    const auto wait = [](Time release, Time arrival) {
        return std::max<Time>(0, release - arrival);
    };
    const auto arrival_at = [&](std::size_t index) {
        return add(first.to_boundary, remaining_time(first.edges.first(index), {0, 1.0}));
    };

    // Обычно перекрёсток освобождается на следующем узле. Если его нет
    // в выдаче, прибытие к перекрёстку даёт нижнюю оценку ожидания.
    const auto after_crossing = std::min(order.junction_index + 1, first.edges.size());
    const auto keep_order = wait(arrival_at(after_crossing), other_to_boundary);
    const auto delay = wait(order.clearance, arrival_at(wait_at));
    auto give_way = delay;

    // Учитываем только добавленное ожидание. Если робот подъедет уже
    // после освобождения, он проедет одинаково в обоих вариантах.
    for (const auto& dependent : dependents) {
        const auto before = wait(dependent.release, dependent.arrival);
        const auto after = wait(add(dependent.release, delay), dependent.arrival);
        give_way = add(give_way, after - before);
    }
    return {keep_order, give_way};
}

std::size_t GrantWindow::limit(std::span<const std::uint32_t> nodes,
                              std::span<const std::uint32_t> edges,
                              Time already_issued,
                              const std::function<bool(std::uint32_t)>& can_wait,
                              const std::function<bool(std::size_t)>& can_stop) const {
    if (nodes.empty() || nodes.size() - 1 != edges.size() || already_issued < 0)
        throw std::invalid_argument("invalid grant window route");

    std::size_t before_target = 0;
    // Нужен только ответ, превышен ли ориентир. Дальше сумму не наращиваем.
    auto travel = std::min(already_issued, target + 1);
    for (std::size_t i = 0; i < edges.size(); ++i) {
        travel += std::min(durations_.at(edges[i]), target + 1 - travel);
        if (travel > target && before_target) return before_target;
        const auto count = i + 1;
        if (count == edges.size()) {
            return (!can_stop || can_stop(count)) ? count : before_target;
        }

        const auto node = nodes[count];
        if (inside_corridor(node)) continue;
        // Ставим промежуточную границу там, где есть боковой выезд.
        // Встречное ребро в коридоре и ребро следующего шага по тому же пути не подходят.
        const auto& exits = outgoing_.at(node);
        const bool has_exit = std::ranges::any_of(exits, [&](auto to) {
            return to != nodes[count - 1] && to != nodes[count + 1];
        });
        if (!has_exit || !can_wait(node) || (can_stop && !can_stop(count))) continue;
        if (travel > target) return count;
        before_target = count;
    }
    return 0;
}

} // namespace traffic
