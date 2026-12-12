#pragma once

#include "traffic/FixedRouteGate.hpp"
#include "traffic/ParkingExit.hpp"

namespace traffic {

struct TransitSnapshot {
    std::span<const TrafficOccupant> occupants;
    std::span<const ProtectedRoute> bases;
    std::span<const std::uint32_t> goals;
    std::span<const ParkingContinuation> exits;
};

struct TransitMove {
    std::string robot;
    routing::Route route;
};

struct TransitYield {
    static constexpr double max_wait_seconds = 30;
    static constexpr double state_margin_seconds = 0.5;

    std::vector<TransitMove> moves;
    double seconds = 0; // Время до освобождения с запасом на подтверждения.
};

// Прогноз. Возвращает переезды, после которых весь короткий путь проходим.
// budget — выигрыш короткого пути перед объездом или остаток срока ожидания.
std::optional<TransitYield> plan_transit_yield(const Graph& graph, routing::Router& router,
    const GrantWindow& window, const TransitSnapshot& snapshot, const ProtectedRoute& wanted,
    std::span<const std::string> idle, double budget);

// Повторная проверка конкретной стоянки перед началом служебного переезда.
std::optional<routing::Route> transit_parking_path(const Graph& graph, routing::Router& router,
    const GrantWindow& window, const TransitSnapshot& snapshot, const std::string& robot,
    std::uint32_t from, std::uint32_t destination);

} // namespace traffic
