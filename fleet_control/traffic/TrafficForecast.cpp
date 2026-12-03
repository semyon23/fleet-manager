#include "TrafficForecast.hpp"
#include "TravelTime.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <unordered_set>

namespace traffic {
namespace {

std::optional<double> fraction_on_edge(
    const GraphNode& from, const GraphNode& to, const ForecastPose& pose, double tolerance) {
    const double dx = to.x - from.x, dy = to.y - from.y;
    const double length_sq = dx * dx + dy * dy;
    if (!(length_sq > 0.0)) return std::nullopt;

    const double x = pose.x - from.x, y = pose.y - from.y;
    const double fraction = (x * dx + y * dy) / length_sq;
    if (!(fraction >= 0.0 && fraction <= 1.0) ||
        !(std::hypot(x - dx * fraction, y - dy * fraction) <= tolerance)) return std::nullopt;
    return fraction;
}

Time estimated_release(Time now, Time duration, const ForecastProgress& progress,
                       const ForecastLimits& limits) {
    if (progress.observed_at < 0 || progress.observed_at > now ||
        now - progress.observed_at > limits.max_sample_age ||
        !std::isfinite(progress.remaining_fraction) ||
        progress.remaining_fraction < 0.0 || progress.remaining_fraction > 1.0 ||
        progress.incoming_remaining < 0) {
        return kForever;
    }

    // Отсчитываем от now целиком: давность кадра не доказывает продвижение.
    const auto on_edge = std::max(1.0L, std::ceil(
        static_cast<long double>(duration) * progress.remaining_fraction));
    const auto remaining = progress.incoming_remaining + on_edge;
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

std::optional<ForecastProgress> TrafficForecast::progress_at(
    const Graph& graph, std::span<const std::uint32_t> edges, std::size_t reached,
    const ForecastPose& pose, double tolerance) const {
    if (reached >= edges.size() || graph.map_id != resources_.map_id() ||
        graph.version != resources_.version() ||
        !std::isfinite(tolerance) || tolerance < 0.0) return std::nullopt;

    const auto& next = edges_.at(edges[reached]);
    const auto& from = graph.nodes.at(next.from);
    const auto& to = graph.nodes.at(next.to);
    const double hx = std::cos(pose.theta), hy = std::sin(pose.theta);
    const auto forward = [&](const GraphNode& start, const GraphNode& end) {
        return (end.x - start.x) * hx + (end.y - start.y) * hy > 0.0;
    };
    const auto outgoing = fraction_on_edge(from, to, pose, tolerance);
    if (outgoing && *outgoing > 0.0 && *outgoing < 1.0 && forward(from, to)) {
        return ForecastProgress{pose.observed_at, 1.0 - *outgoing};
    }

    // У транзитного узла робот может обновить lastNodeId чуть раньше центра.
    // Проверяем, что поза ещё на входящем ребре у этого узла.
    if (reached == 0 || !(std::hypot(pose.x - from.x, pose.y - from.y) <= tolerance))
        return std::nullopt;
    const auto& previous = edges_.at(edges[reached - 1]);
    if (previous.to != next.from) return std::nullopt;
    const auto& before = graph.nodes.at(previous.from);
    const auto incoming = fraction_on_edge(before, from, pose, tolerance);
    if (!incoming || !(forward(before, from) || forward(from, to))) return std::nullopt;

    // До освобождения нужен остаток входящего и всё исходящее ребро.
    // Каждое считается со своим ограничением скорости.
    const auto remaining = std::ceil((1.0L - *incoming) * previous.duration);
    if (remaining >= static_cast<long double>(kForever)) return std::nullopt;
    return ForecastProgress{pose.observed_at, 1.0, static_cast<Time>(remaining)};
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

        const auto count = base.progress
            ? std::min({base.edges.size(), base.progress->confirmed_edges, limits.max_edges})
            : std::size_t{0};
        Time release = kForever;
        plan.clear();
        for (std::size_t i = 0; i < base.edges.size(); ++i) {
            const auto edge_id = base.edges[i];
            const auto& edge = edges_.at(edge_id);
            if (edge.from != base.nodes[i] || edge.to != base.nodes[i + 1]) {
                throw std::invalid_argument("forecast edge topology mismatch");
            }
            if (i >= count) {
                release = kForever;
            } else if (i == 0) {
                release = estimated_release(now, edge.duration, *base.progress, limits);
            } else if (edge.duration < kForever - release - limits.release_margin) {
                // Запас на каждом проезде учитывает погрешность скорости и повороты.
                release += edge.duration + limits.release_margin;
            } else {
                release = kForever;
            }
            // Повтор ресурса дальше по маршруту продлит занятость до поздней даты.
            plan.push_back({resources_.node_resource(base.nodes[i]), {now, release}});
            plan.push_back({resources_.lane_resource(edge_id), {now, release}});
        }
        plan.push_back({resources_.node_resource(base.nodes.back()), {now, kForever}});
        if (table.try_replace(base.robot, plan)) {
            return std::nullopt;
        }
    }
    return table;
}

std::optional<Time> TrafficForecast::waiting_time(
    const ReservationTable& table, Time now, RobotId robot,
    std::span<const std::uint32_t> edges) const {
    Time arrival = now;
    Time waiting = 0;
    for (const auto edge_id : edges) {
        const auto& edge = edges_.at(edge_id);
        const auto lane = table.safe_intervals(resources_.lane_resource(edge_id), {now, kForever}, robot);
        const auto node = table.safe_intervals(resources_.node_resource(edge.to), {now, kForever}, robot);
        if (lane.empty() || node.empty()) return std::nullopt;

        // Штатная выдача ждёт, пока освободятся и проезд, и следующий узел.
        const auto departure = std::max({arrival, lane.front().begin, node.front().begin});
        if (edge.duration >= kForever - departure) return std::nullopt;
        waiting += departure - arrival;
        arrival = departure + edge.duration;
    }
    return waiting;
}

}  // namespace traffic
