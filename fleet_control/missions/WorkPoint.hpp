#pragma once

#include "missions/Mission.hpp"
#include "traffic/GrantWindow.hpp"
#include "traffic/ParkingExit.hpp"

#include <string_view>

namespace fms::v1 { class RobotStatus; }

namespace work_point {

struct Visit {
    std::string map;
    std::string node;
    std::int64_t completed_at;
};

bool simple_move(const Mission& mission);
bool same_move_queue(const Mission& first, const Mission& other);
bool before(const Mission& left, const Mission& right);
std::optional<std::size_t> current_stop(const Mission& mission);
bool move_turn(const Mission& mission, std::span<Mission* const> active, bool issued);
bool can_assign_move(const Mission& mission, std::span<Mission* const> active);

// Одна остановка обслуживает одну заявку из уже ожидавшей очереди.
bool already_served(const Mission& waiting, std::size_t step, const Visit* visit,
                    std::span<Mission* const> active = {});

std::string_view pickup_load(const MissionStep& step);
const std::string& drop_source(const MissionStep& step);
bool supplies(const Mission& source, const Mission& pickup, std::size_t step, bool completed);
bool load_fits(const Mission& mission, const fms::v1::RobotStatus& robot);

bool approach_cleared(const traffic::GrantWindow& window, std::span<const std::uint32_t> arrivals,
                      std::optional<std::uint32_t> actual, std::span<const std::uint32_t> held);

// Физические цели оставшихся шагов других миссий, включая заявки в очереди.
std::vector<std::uint32_t> remaining_arrival_nodes(const Graph& graph, std::span<Mission* const> active,
                                                  std::string_view departing_robot);

// Путь до ближайшего места по времени маршрута. Резервы и цели остаются
// доступны очереди, если поставить робота в выбранную точку.
std::optional<routing::Route> departure(
    const Graph& graph, routing::Router& router, const traffic::GrantWindow& window,
    std::uint32_t from, std::span<const std::uint32_t> occupied, std::span<const std::uint32_t> goals,
    std::span<const traffic::ParkingContinuation> continuations, std::span<const std::uint32_t> parked = {},
    const routing::Router::AllowEdge& clear = {});

} // namespace work_point
