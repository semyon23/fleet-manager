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
