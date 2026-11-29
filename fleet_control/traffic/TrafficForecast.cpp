#include "TrafficForecast.hpp"
#include "TravelTime.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <unordered_set>

namespace traffic {
namespace {

Time estimated_release(Time now, Time duration, const ForecastProgress& progress,
                       const ForecastLimits& limits) {
    if (progress.observed_at < 0 || progress.observed_at > now ||
        now - progress.observed_at > limits.max_sample_age ||
        !std::isfinite(progress.remaining_fraction) ||
        progress.remaining_fraction < 0.0 || progress.remaining_fraction > 1.0) {
        return kForever;
    }

    // Отсчитываем от now целиком: давность кадра не доказывает продвижение.
    const auto remaining = std::max(1.0L, std::ceil(
        static_cast<long double>(duration) * progress.remaining_fraction));
    if (remaining >= static_cast<long double>(kForever - now - limits.release_margin)) {
        return kForever;
    }
    return now + limits.release_margin + static_cast<Time>(remaining);
}

}  // namespace

TrafficForecast::TrafficForecast(const Graph& graph, double default_speed)
    : resources_(graph) {
    if (!std::isfinite(default_speed) || default_speed <= 0.0) {
        throw std::invalid_argument("invalid forecast default speed");
    }
    edges_.reserve(graph.edges.size());
    for (const auto& edge : graph.edges) {
        edges_.push_back({edge.from, edge.to, travel_time(edge, default_speed)});
    }
}

std::optional<ReservationTable> TrafficForecast::build(
    Time now, std::span<const ForecastBase> bases, const ForecastLimits& limits) const {
    if (now < 0 || now == kForever || limits.max_sample_age < 0 || limits.release_margin < 0) {
        throw std::invalid_argument("invalid traffic forecast time");
    }

    ReservationTable table(resources_);
    std::unordered_set<RobotId> owners;
    owners.reserve(bases.size());
    std::vector<TimedReservation> plan;
    for (const auto& base : bases) {
        if (base.nodes.empty() || base.edges.size() != base.nodes.size() - 1) {
            throw std::invalid_argument("invalid forecast base");
        }
        if (!owners.insert(base.robot).second) {
            return std::nullopt;
        }

        Time release = kForever;
        if (base.progress && !base.edges.empty()) {
            release = estimated_release(now, edges_.at(base.edges.front()).duration,
                                        *base.progress, limits);
        }
        plan.clear();
        // Прогнозируем освобождение только текущего узла и текущего проезда.
        // Повтор того же ресурса далее объединится с интервалом до kForever.
        for (std::size_t i = 0; i < base.nodes.size(); ++i) {
            plan.push_back({resources_.node_resource(base.nodes[i]),
                            {now, i == 0 ? release : kForever}});
        }
        for (std::size_t i = 0; i < base.edges.size(); ++i) {
            const auto edge_id = base.edges[i];
            const auto& edge = edges_.at(edge_id);
            if (edge.from != base.nodes[i] || edge.to != base.nodes[i + 1]) {
                throw std::invalid_argument("forecast edge topology mismatch");
            }
            plan.push_back({resources_.lane_resource(edge_id),
                            {now, i == 0 ? release : kForever}});
        }
        if (table.try_replace(base.robot, plan)) {
            return std::nullopt;
        }
    }
    return table;
}

}  // namespace traffic
