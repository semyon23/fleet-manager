#include <catch2/catch_test_macros.hpp>

#include "traffic/Deadlock.hpp"

using namespace traffic;

TEST_CASE("Only mutually waiting robots are in the cycle", "[traffic-deadlock]") {
    const std::array<TrafficDependency, 6> waits{{
        {"follower", "A"}, {"A", "B"}, {"B", "A"},
        {"parked-wait", "parked"}, {"X", "Y"}, {"Y", "X"}}};
    const auto cycles = waiting_cycles(waits);
    REQUIRE(cycles.size() == 2);
    CHECK((cycles[0] == std::vector<std::size_t>{1, 2}));
    CHECK((cycles[1] == std::vector<std::size_t>{4, 5}));
}

TEST_CASE("The first deadlock maneuver reserves only the passage to the pocket", "[traffic-deadlock]") {
    Graph graph{.map_id = "map", .version = 1};
    graph.nodes.resize(4);
    for (std::uint32_t i = 0; i < graph.nodes.size(); ++i) {
        graph.nodes[i].id = std::to_string(i);
        graph.node_index.emplace(graph.nodes[i].id, i);
    }
    // 0---1---2, with a passing pocket 3 off junction 1.
    for (const auto& [from, to] : std::array<std::pair<std::uint32_t, std::uint32_t>, 6>{
             {{0, 1}, {1, 0}, {1, 2}, {2, 1}, {1, 3}, {3, 1}}}) {
        graph.edges.push_back({std::to_string(graph.edges.size()), from, to, 1.0});
    }

    std::array<ProtectedRoute, 2> held{{
        {"A", "a/s0", "map", 1, {0}, {}, 0},
        {"B", "b/s0", "map", 1, {2}, {}, 0}}};
    std::vector<TrafficOccupant> occupants{
        {"A", "map", "0", false, true}, {"B", "map", "2", false, true}};
    const auto can_wait = [](auto node) { return node == 3; };
    const std::array<DeadlockRequest, 2> pair{{
        {held[0], 2, 1, 500, can_wait}, {held[1], 0, 1, 0, can_wait}}};
    const FixedRouteGate gate;

    SECTION("same first blockers as ordinary grants") {
        auto wanted = held[0];
        wanted.nodes = {0, 1, 2};
        wanted.edges = {0, 2};
        const auto result = gate.plan_extension(graph, occupants, held, wanted, can_wait);
        CHECK_FALSE(result.granted);
        CHECK(result.blocking_robot == "B");
    }
    SECTION("exact reserves follow confirmed positions") {
        const auto move = plan_deadlock_move(graph, 1.0, gate, occupants, held, pair);
        REQUIRE(move);
        const auto peer = 1 - move->participant;
        REQUIRE(move->grant_edges == 2);
        CHECK(move->route.nodes[2] == 3);
        CHECK(move->route.nodes.back() == pair[move->participant].goal);

        auto& mover = held[move->participant];
        mover.nodes.assign(move->route.nodes.begin(), move->route.nodes.begin() + 3);
        mover.edges.assign(move->route.edges.begin(), move->route.edges.begin() + 2);
        auto crossing = held[peer];
        crossing.nodes.push_back(1);
        crossing.nodes.push_back(pair[peer].goal);
        crossing.edges = peer == 0 ? std::vector<std::uint32_t>{0, 2}
                                   : std::vector<std::uint32_t>{3, 1};
        CHECK_FALSE(gate.check(graph, occupants, held, crossing).granted);
        mover.reached = 2;  // Телеметрия подтвердила прибытие в карман.
        CHECK(gate.check(graph, occupants, held, crossing).granted);

        held[peer] = crossing;
        auto resume = mover;
        resume.nodes = move->route.nodes;
        resume.edges = move->route.edges;
        CHECK_FALSE(gate.check(graph, occupants, held, resume).granted);
        held[peer].reached = 2;  // Встречный робот подтвердил освобождение коридора.
        CHECK(gate.check(graph, occupants, held, resume).granted);
    }
    SECTION("the corridor has no pocket") {
        graph.edges.resize(4);
        CHECK_FALSE(plan_deadlock_move(graph, 1.0, gate, occupants, held, pair));
    }
    SECTION("a parked robot occupies the pocket") {
        occupants.push_back({"parked", "map", "3", true, false});
        CHECK_FALSE(plan_deadlock_move(graph, 1.0, gate, occupants, held, pair));
    }
    SECTION("the pocket must remain available to wait in") {
        auto denied = pair;
        denied[0].can_wait = denied[1].can_wait = [](auto) { return false; };
        CHECK_FALSE(plan_deadlock_move(graph, 1.0, gate, occupants, held, denied));
    }
    SECTION("an outstanding base excludes the pair from a new maneuver") {
        held[0].nodes.push_back(1);
        held[0].edges.push_back(0);
        CHECK_FALSE(plan_deadlock_move(graph, 1.0, gate, occupants, held, pair));
    }
}

TEST_CASE("Opposing missions can clear the corridor and retain a way to the next goal", "[traffic-deadlock]") {
    constexpr std::uint32_t L = 0, J = 1, X = 2, K = 3, R = 4, P = 5, H = 6;
    Graph graph{.map_id = "map", .version = 1};
    graph.nodes.resize(7);
    for (std::uint32_t i = 0; i < graph.nodes.size(); ++i) {
        graph.nodes[i].id = std::to_string(i);
        graph.node_index.emplace(graph.nodes[i].id, i);
    }
    // L–J–X–K–R is the shared corridor. L–P–R is the bypass, L–H the next step.
    for (const auto& [from, to] : std::array<std::pair<std::uint32_t, std::uint32_t>, 7>{{
             {L, J}, {J, X}, {X, K}, {K, R}, {L, P}, {P, R}, {L, H}}}) {
        const auto length = from == P || to == P ? 8.0 : 2.0;
        graph.edges.push_back({std::to_string(graph.edges.size()), from, to, length});
        graph.edges.push_back({std::to_string(graph.edges.size()), to, from, length});
    }

    const std::array<ProtectedRoute, 2> held{{
        {"A", "a/s1", "map", 1, {L}, {}, 0}, {"B", "b/s1", "map", 1, {R}, {}, 0}}};
    std::vector<TrafficOccupant> occupants{{"A", "map", "0", true, true},
                                           {"B", "map", "4", true, true}};
    const auto can_wait = [](auto) { return false; };
    const std::array<DeadlockRequest, 2> pair{{
        {held[0], K, 1, 500, can_wait}, {held[1], J, 1, 0, can_wait, H}}};
    const FixedRouteGate gate;

    SECTION("A can use the corridor while B waits and can later use the bypass") {
        const auto move = plan_deadlock_move(graph, 1.0, gate, occupants, held, pair);
        REQUIRE(move);
        CHECK(move->participant == 0);
        CHECK(move->grant_edges == 3);
        CHECK((move->route.nodes == std::vector<std::uint32_t>{L, J, X, K}));
    }
    SECTION("A permanent occupation of the next goal prevents the maneuver") {
        occupants.push_back({"parked", "map", "6", true, false});
        CHECK_FALSE(plan_deadlock_move(graph, 1.0, gate, occupants, held, pair));
    }
}
