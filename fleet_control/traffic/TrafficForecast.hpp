#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "maps/Graph.hpp"
#include "traffic/ReservationTable.hpp"

namespace traffic {

struct ForecastProgress {
    Time observed_at;
    double remaining_fraction;  // Доля первого ребра, которую осталось проехать, от 0 до 1.
};

struct ForecastBase {
    RobotId robot;
    // Остаток защищённого участка от последнего подтверждённого узла.
    // Стоящий робот без маршрута занимает один узел.
    std::span<const std::uint32_t> nodes;
    std::span<const std::uint32_t> edges;
    // Только при подтверждённом движении по первому ребру выданного участка.
    std::optional<ForecastProgress> progress;
};

struct ForecastLimits {
    Time max_sample_age;  // Максимальная давность подтверждённого состояния, мс.
    Time release_margin;  // Добавка к расчётной длительности, мс.
};

// Один экземпляр на версию карты и расчётную скорость.
// build принимает все занятые ресурсы карты и время в той же шкале, что и SIPP.
// Полученную таблицу используем для search со start_time == now.
// nullopt означает противоречивую занятость. Прогноз описывает только выбор
// маршрута. Подтверждать проезд по нему должен BaseGuard по фактическим данным.
class TrafficForecast {
public:
    TrafficForecast(const Graph& graph, double default_speed);

    std::optional<ReservationTable> build(
        Time now, std::span<const ForecastBase> bases, const ForecastLimits& limits) const;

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
