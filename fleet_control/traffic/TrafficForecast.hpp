#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "maps/Graph.hpp"
#include "traffic/ReservationTable.hpp"

namespace traffic {

struct ForecastPose {
    Time observed_at;
    double x;
    double y;
    double theta;
};

struct ForecastProgress {
    Time observed_at;
    double remaining_fraction;  // Доля первого ребра, которую осталось проехать, от 0 до 1.
    Time incoming_remaining = 0;  // Время до центра транзитного узла, мс.
    std::size_t confirmed_edges = 1; // От текущего узла, без ещё не подтверждённой выдачи.
};

struct ForecastBase {
    RobotId robot;
    // Остаток защищённого участка от последнего подтверждённого узла.
    // Стоящий робот без маршрута занимает один узел.
    std::span<const std::uint32_t> nodes;
    std::span<const std::uint32_t> edges;
    // Подтверждённое движение через начальный узел или по первому выданному ребру.
    std::optional<ForecastProgress> progress;
};

struct ForecastLimits {
    Time max_sample_age;  // Максимальная давность подтверждённого состояния, мс.
    Time release_margin;  // Добавка к расчётной длительности, мс.
    std::size_t max_edges = 4;
};

// Один экземпляр на версию карты и расчётную скорость.
// build принимает все занятые ресурсы карты и время в той же шкале, что и SIPP.
// Полученную таблицу используем для search со start_time == now.
// nullopt означает противоречивую занятость. Прогноз описывает только выбор
// маршрута. Подтверждать проезд по нему должен BaseGuard по фактическим данным.
class TrafficForecast {
public:
    TrafficForecast(const Graph& graph, double default_speed);

    // edges содержит подтверждённые рёбра шага, включая пройденные.
    // reached указывает на первое ребро после последнего сообщённого узла.
    std::optional<ForecastProgress> progress_at(
        const Graph& graph, std::span<const std::uint32_t> edges, std::size_t reached,
        const ForecastPose& pose, double tolerance) const;

    std::optional<ReservationTable> build(
        Time now, std::span<const ForecastBase> bases, const ForecastLimits& limits) const;

    // Задержка на выбранном пути. Таблица из build: все резервы начинаются в now.
    // nullopt — на пути есть ресурс без срока освобождения.
    std::optional<Time> waiting_time(
        const ReservationTable& table, Time now, RobotId robot,
        std::span<const std::uint32_t> edges) const;

private:
    struct Edge {
        std::uint32_t from;
        std::uint32_t to;
        Time duration;
    };

    ResourceMap resources_;
    std::vector<Edge> edges_;
};

}  // namespace traffic
