#pragma once

#include "traffic/TrafficForecast.hpp"

#include <functional>

namespace traffic {

// Одна версия карты. Подбирает размер уже проверенной выдачи.
// Прогноз помогает выбрать момент продления и не снимает занятость ресурсов.
class GrantWindow {
public:
    static constexpr Time renew_before = 5'000;

    GrantWindow(const Graph& graph, double default_speed);

    // У узла два различных выезда и оба имеют встречное ребро.
    // Такое место считается частью двустороннего коридора без бокового выезда.
    bool inside_corridor(std::uint32_t node) const;

    Time remaining_time(std::span<const std::uint32_t> edges,
                        const ForecastProgress& progress) const;

    // nodes начинается в последней выданной точке, далее идёт свободный участок.
    // Возвращает число новых рёбер, включая проезд до выбранной точки ожидания.
    // can_stop получает индекс в nodes и проверяет также конец свободного участка.
    // Ноль означает, что весь прежний base остаётся в силе.
    std::size_t limit(std::span<const std::uint32_t> nodes,
                      std::span<const std::uint32_t> edges,
                      Time already_issued,
                      const std::function<bool(std::uint32_t)>& can_wait,
                      const std::function<bool(std::size_t)>& can_stop = {}) const;

private:
    static constexpr Time target = 15'000;
    std::vector<Time> durations_;
    std::vector<std::vector<std::uint32_t>> outgoing_;
    std::vector<bool> corridor_nodes_;
};

} // namespace traffic
