#include "traffic/GroupPassage.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>

using namespace traffic;

TEST_CASE("Passage order accounts for all arrivals", "[group-passage]") {
    // №6 can clear before №9 arrives. №7 may approach while №6 crosses.
    std::array<PassageTiming, 4> requests{{
        {8'000, 14'000, {1, 200}, true},
        {20'000, 8'000, {1, 0}, true},
        {44'000, 8'000, {1, 0}, true},
        {41'000, 13'000, {1, 0}, true},
    }};
    CHECK(first_passage(requests) == 0);

    // №9 now reaches the entry ahead of №6 and can clear it first.
    requests[3].entry = 3'000;
    CHECK(first_passage(requests) == 3);

    // Occupied exit makes №9 ineligible for first place despite arrival.
    requests[3].can_go_first = false;
    CHECK(first_passage(requests) == 0);
}

TEST_CASE("Nearly equal passage times favour the aged request", "[group-passage]") {
    std::array<PassageTiming, 3> requests{{
        {0, 7'000, {1, 0}, true},
        {250, 7'000, {2, 30'000}, true},
        {0, 7'000, {1, 0}, false},
    }};
    CHECK(first_passage(requests) == 1);

    // No ordering grants motion when each first exit fails the hard checks.
    for (auto& request : requests) request.can_go_first = false;
    CHECK_FALSE(first_passage(requests));
}

TEST_CASE("Following compares both orders through a merge", "[following-passage]") {
    Graph graph;
    graph.nodes.resize(4);
    graph.edges = {{"AX", 0, 2, 12}, {"BX", 1, 2, 2}, {"XY", 2, 3, 4}};
    const GrantWindow window(graph, 1.0);
    constexpr std::array a{0U, 2U, 3U}, b{1U, 2U, 3U};
    constexpr std::array ea{0U, 2U}, eb{1U, 2U};
    const IntersectionApproach far{a, ea, 0}, near{b, eb, 0};
    const std::array ranks{GrantRank{1, 0}, GrantRank{1, 0}};
    CHECK(first_following_approach(window, {far, near}, ranks) == 1);
    CHECK(first_following_approach(window, {near, far}, ranks) == 0);
}

// Две машины едут к одной станции за пределами ближайшей выдачи.
// Тот, кто может освободить чужую цель, получает проверенный выход первым.
TEST_CASE("A group can clear a passage before reaching a shared station", "[group-progress]") {
    Graph graph;
    graph.nodes.resize(15);
    const GrantWindow window(graph, 1.0);
    constexpr std::array visitor{0U, 2U, 3U, 4U, 5U, 6U, 7U};
    constexpr std::array park{1U, 2U, 3U, 4U, 5U, 6U, 7U};
    constexpr std::array inbound{8U, 3U, 2U, 0U};
    constexpr std::array cross{9U, 4U, 3U, 8U, 10U};
    std::array requests{
        StoppedPassage{park, {12, 300'000}, GrantWindow::PassageEdges{0b1111}, true},
        StoppedPassage{visitor, {1, 10}, GrantWindow::PassageEdges{0b1111}, true},
        StoppedPassage{inbound, {1, 0}, GrantWindow::PassageEdges{0b111}, true},
        StoppedPassage{cross, {1, 0}, GrantWindow::PassageEdges{0b0010}, false},
    };

    // Станция 7 пока закрыта. После общей полосы можно остановиться на узле 6.
    auto stop = [](std::size_t robot, std::size_t i) { return robot < 2 && i == 5; };
    const auto selected = first_stopped_exit(window, requests, stop);
    REQUIRE(selected.has_value());
    CHECK(selected->member == 1);
    CHECK(selected->edges == 5);

    std::swap(requests[0], requests[1]);
    const auto reversed = first_stopped_exit(window, requests, stop);
    REQUIRE(reversed.has_value());
    CHECK(reversed->member == 0);

    requests[0].ready = false;
    const auto only_confirmed = first_stopped_exit(window, requests, stop);
    REQUIRE(only_confirmed.has_value());
    CHECK(only_confirmed->member == 1);

    const auto blocked = [](std::size_t, std::size_t) { return false; };
    CHECK_FALSE(first_stopped_exit(window, requests, blocked));
}

// Отказ первой точки сам по себе не закрывает ближайший проезд.
// Отдельный встречный участок за выходом остаётся в horizon.
TEST_CASE("A passage ends before a second independent conflict", "[group-progress]") {
    Graph graph;
    graph.nodes.resize(18);
    const GrantWindow window(graph, 1.0);
    constexpr std::array path{0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 10U, 11U, 12U, 13U, 14U};
    const GrantWindow::PassageEdges shared{0b10000011};
    CHECK(window.shared_exit(path, 8, shared, [](auto i) { return i == 6; }) == 6);
    CHECK(window.shared_exit(path, 8, shared, [](auto i) { return i == 8; }) == 0);
    CHECK(window.shared_exit(path, 4, shared, [](auto i) { return i == 6; }) == 0);
}
