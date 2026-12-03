#include <catch2/catch_test_macros.hpp>

#include <array>
#include <utility>

#include "traffic/ParkingExit.hpp"

namespace {

constexpr std::uint32_t n003 = 0, n002 = 1, n001 = 2, n004 = 3, n033 = 4;
constexpr std::uint32_t side_start = 5, side_goal = 6;

Graph yard() {
    Graph graph;
    graph.nodes.resize(7);
    const auto road = [&](std::uint32_t from, std::uint32_t to) {
        graph.edges.push_back({std::to_string(graph.edges.size()), from, to, 1.0});
    };
    // У n003 два пути к n033. Стоянки n001 и n004 закрывают их по одному.
    road(n003, n002);
    road(n002, n001);
    road(n001, n033);
    road(n003, n004);
    road(n004, n033);
    road(side_start, side_goal);
    return graph;
}

} // namespace

TEST_CASE("Parking is delayed only when it removes the last available exit", "[parking-exit]") {
    const auto graph = yard();
    routing::Router router(graph, 1.0);
    const std::array steps{traffic::ParkingContinuation{n003, n033}};
    const std::array parked_at_n004{n004};

    // Первый шаг уже заканчивается в n003. Вторая стоянка перекроет продолжение.
    const auto blocked = traffic::parking_blocks_exit(router, n001, parked_at_n004, steps);
    REQUIRE(blocked);
    CHECK(*blocked == 0);

    // После подтверждённого освобождения n004 путь через него доступен.
    CHECK_FALSE(traffic::parking_blocks_exit(router, n001, {}, steps));
    CHECK_FALSE(traffic::parking_blocks_exit(router, side_goal, parked_at_n004, steps));
    CHECK_FALSE(traffic::parking_blocks_exit(router, n004, parked_at_n004, steps));

    const std::array both_parked{n001, n004};
    CHECK_FALSE(traffic::parking_blocks_exit(router, side_goal, both_parked, steps));
}

TEST_CASE("Parking exit checks use the direction and availability of each road", "[parking-exit]") {
    auto graph = yard();
    auto& alternate = graph.edges[3]; // n003 → n004
    REQUIRE(alternate.from == n003);
    REQUIRE(alternate.to == n004);

    SECTION("only the opposite direction is open") {
        std::swap(alternate.from, alternate.to);
    }
    SECTION("the alternate road is closed") {
        alternate.max_speed = 0.0;
    }

    routing::Router router(graph, 1.0);
    const std::array steps{traffic::ParkingContinuation{n003, n033}};
    CHECK(traffic::parking_blocks_exit(router, n001, {}, steps).has_value());
}

TEST_CASE("Parking exit identifies the affected continuation among other missions", "[parking-exit]") {
    routing::Router router(yard(), 1.0);
    const std::array parked{n004};
    const std::array steps{
        traffic::ParkingContinuation{side_start, side_goal}, // Независимое движение.
        traffic::ParkingContinuation{n033, n033},            // Робот уже на цели.
        traffic::ParkingContinuation{n003, n033}};
    const auto blocked = traffic::parking_blocks_exit(router, n001, parked, steps);
    REQUIRE(blocked);
    CHECK(*blocked == 2);

    // Стоянка может закрыть не только ребро пути, но и сам его старт или цель.
    CHECK(traffic::parking_blocks_exit(router, n003, parked, steps) == std::size_t{2});
    CHECK(traffic::parking_blocks_exit(router, side_goal, parked, steps) == std::size_t{0});
}

TEST_CASE("A new continuation can be checked against already reserved parking", "[parking-exit]") {
    routing::Router router(yard(), 1.0);
    const traffic::ParkingContinuation step{n003, n033};
    const std::array parked_at_n004{n004};
    const std::array parked_and_reserved{n004, n001};
    CHECK(traffic::parking_exit_available(router, step, parked_at_n004));
    CHECK_FALSE(traffic::parking_exit_available(router, step, parked_and_reserved));
}
