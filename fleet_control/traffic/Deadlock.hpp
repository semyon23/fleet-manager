#pragma once

#include "traffic/FixedRouteGate.hpp"

#include <array>
#include <optional>
#include <string_view>

namespace traffic {

struct TrafficDependency {
    std::string_view robot;
    std::string_view blocker;
};

// Один первый блокирующий робот на заявку. Возвращаем индексы участников циклов.
std::vector<std::vector<std::size_t>> waiting_cycles(std::span<const TrafficDependency> waits);

struct DeadlockRequest {
    const ProtectedRoute& base;
    std::uint32_t goal;
    std::uint32_t priority;
    std::uint64_t wait_ms;
    FixedRouteGate::CanWait can_wait;
    std::optional<std::uint32_t> next_goal = std::nullopt;
};

struct DeadlockMove {
    std::size_t participant;
    routing::Route route;     // До прежней цели шага, начиная с последнего узла base.
    std::size_t grant_edges;  // Разрешается только первый непрерывный участок.
};

// Только расчёт. На каждый следующий манёвр нужен новый фактический снимок.
std::optional<DeadlockMove> plan_deadlock_move(
    const Graph& graph, double speed, const FixedRouteGate& gate,
    std::span<const TrafficOccupant> occupants, std::span<const ProtectedRoute> held,
    const std::array<DeadlockRequest, 2>& pair);

} // namespace traffic
