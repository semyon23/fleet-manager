#include "GrantWindow.hpp"
#include "TravelTime.hpp"

#include <algorithm>
#include <cmath>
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
