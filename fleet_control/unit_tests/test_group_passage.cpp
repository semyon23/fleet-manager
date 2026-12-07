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
