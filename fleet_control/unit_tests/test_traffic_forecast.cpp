#include <catch2/catch_test_macros.hpp>

#include <array>
#include <optional>
#include <span>
#include <vector>

#include "traffic/BaseGuard.hpp"
#include "traffic/SippPlanner.hpp"
#include "traffic/TrafficForecast.hpp"

namespace {

using namespace traffic;

constexpr Time now = 1'000;
constexpr ForecastLimits limits{.max_sample_age = 500, .release_margin = 500};
constexpr std::array start{0U};
constexpr std::array moving_nodes{1U, 4U};
constexpr std::array moving_edges{4U};
constexpr ForecastProgress close_to_exit{.observed_at = now, .remaining_fraction = 0.125};

Graph test_map() {
    // 0 → 1 → 2 за 2 с. Объезд 0 → 3 → 2 за 10 с. Робот 2 едет из 1 в 4.
    Graph graph;
    graph.map_id = "traffic-forecast";
    graph.version = 1;
    graph.nodes.resize(5);
    graph.edges = {
        {"01", 0, 1, 1.0}, {"12", 1, 2, 1.0},
        {"03", 0, 3, 5.0}, {"32", 3, 2, 5.0},
        {"14", 1, 4, 16.0}, {"41", 4, 1, 16.0}
    };
    return graph;
}

SippResult choose(const Graph& graph, const ReservationTable& table) {
    return SippPlanner(graph, 1.0).search(
        table, {.robot = 1, .from = 0, .goals = {2}, .start_time = now,
                .latest_arrival = now + 30'000, .max_expansions = 50});
}

}  // namespace

TEST_CASE("traffic forecast: short wait beats detour but does not grant movement", "[traffic-forecast]") {
    const auto graph = test_map();
    BaseGuard guard(graph);
    REQUIRE_FALSE(guard.begin(1, 1, 0));
    REQUIRE_FALSE(guard.begin(2, 1, 1));
    REQUIRE_FALSE(guard.extend(2, 1, moving_nodes, moving_edges));

    const std::array bases{ForecastBase{1, start, {}, std::nullopt},
                           ForecastBase{2, moving_nodes, moving_edges, close_to_exit}};
    const auto table = TrafficForecast(graph, 1.0).build(now, bases, limits);
    REQUIRE(table);
    // Осталась 1/8 от 16 с, плюс 0,5 с запаса. Узел 4 пока занят без срока.
    CHECK(table->safe_intervals(table->resources().lane_resource(4), {now, kForever}) ==
          std::vector<Interval>{{3'500, kForever}});
    CHECK(table->safe_intervals(table->resources().node_resource(4), {now, kForever}).empty());

    const auto result = choose(graph, *table);
    REQUIRE(result.status == SippStatus::Found);
    CHECK(result.edges == std::vector<std::uint32_t>{0, 1});
    CHECK(result.visits.front().departure == 2'500);
    CHECK(result.visits.back().arrival == 4'500);

    constexpr std::array wanted_nodes{0U, 1U};
    constexpr std::array wanted_edges{0U};
    const auto denied = guard.extend(1, 1, wanted_nodes, wanted_edges);
    REQUIRE(denied);
    CHECK(denied->owner == 2);
    // Выдача успешна только после подтверждения прибытия робота 2 в узел 4.
    REQUIRE(guard.advance(2, 1, 1));
    CHECK_FALSE(guard.extend(1, 1, wanted_nodes, wanted_edges));
}

TEST_CASE("traffic forecast: SIPP detours when a shortcut releases late or has no ETA", "[traffic-forecast]") {
    const auto graph = test_map();
    ForecastBase blocker{2, moving_nodes, moving_edges, close_to_exit};

    SECTION("moving, but the shortcut opens too late") {
        blocker.progress->remaining_fraction = 1.0;
    }
    SECTION("stationary and currently holding the node") {
        blocker.progress.reset();
    }
    SECTION("telemetry is outdated") {
        blocker.progress->observed_at = now - limits.max_sample_age - 1;
    }
    SECTION("sample timestamp is from the future") {
        blocker.progress->observed_at = now + 1;
    }
    SECTION("no issued edge out of the current node") {
        blocker.nodes = blocker.nodes.first(1);
        blocker.edges = {};
    }

    const std::array bases{blocker};
    const auto table = TrafficForecast(graph, 1.0).build(now, bases, limits);
    REQUIRE(table);
    const auto result = choose(graph, *table);
    REQUIRE(result.status == SippStatus::Found);
    CHECK(result.edges == std::vector<std::uint32_t>{2, 3});
    CHECK(result.visits.front().departure == now);
    CHECK(result.visits.back().arrival == now + 10'000);
}

TEST_CASE("traffic forecast: a repeated resource stays held", "[traffic-forecast]") {
    const auto graph = test_map();
    constexpr std::array loop_nodes{1U, 4U, 1U};
    constexpr std::array loop_edges{4U, 5U};
    const std::array bases{ForecastBase{2, loop_nodes, loop_edges, close_to_exit}};
    const auto table = TrafficForecast(graph, 1.0).build(now, bases, limits);
    REQUIRE(table);
    CHECK(table->safe_intervals(table->resources().lane_resource(4), {now, kForever}).empty());
    CHECK(table->safe_intervals(table->resources().node_resource(1), {now, kForever}).empty());
}

TEST_CASE("traffic forecast: conflicting snapshot is rejected", "[traffic-forecast]") {
    const auto graph = test_map();
    const std::array bases{ForecastBase{1, start, {}, std::nullopt},
                           ForecastBase{2, start, {}, std::nullopt}};
    CHECK_FALSE(TrafficForecast(graph, 1.0).build(now, bases, limits));
}

TEST_CASE("traffic forecast: a future junction opens after the peer leaves it",
          "[traffic-multi-release]") {
    Graph graph;
    graph.nodes.resize(9);
    graph.edges = {
        {"01", 0, 1, 1}, {"12", 1, 2, 1},
        {"41", 4, 1, 2}, {"15", 1, 5, 3}, {"56", 5, 6, 4},
        {"67", 6, 7, 5}, {"78", 7, 8, 6}
    };
    constexpr std::array peer_nodes{4U, 1U, 5U, 6U, 7U, 8U};
    constexpr std::array peer_edges{2U, 3U, 4U, 5U, 6U};
    ForecastProgress progress{now, 0.5, 0, 5};
    Time junction_opens = 6'000;
    bool second_edge_confirmed = true;
    SECTION("fresh movement predicts at most four confirmed edges") {}
    SECTION("the next edge was reserved locally but is unconfirmed") {
        progress.confirmed_edges = 1;
        second_edge_confirmed = false;
    }
    SECTION("the peer's sample expired") {
        progress.observed_at = now - limits.max_sample_age - 1;
        second_edge_confirmed = false;
    }
    SECTION("still approaching the centre of its reported node") {
        progress.incoming_remaining = 700;
        junction_opens += 700;
    }

    const TrafficForecast forecast(graph, 1.0);
    const std::array bases{ForecastBase{2, peer_nodes, peer_edges, progress}};
    const auto table = forecast.build(now, bases, limits);
    REQUIRE(table);
    const auto& resources = table->resources();
    const auto opens = [&](auto resource) {
        const auto free = table->safe_intervals(resource, {now, kForever});
        return free.empty() ? kForever : free.front().begin;
    };
    // Въезд D в узел 1 ещё не освобождает его. D должен проехать ребро 1–5.
    CHECK(opens(resources.node_resource(1)) == (second_edge_confirmed ? junction_opens : kForever));
    CHECK(opens(resources.lane_resource(3)) == (second_edge_confirmed ? junction_opens : kForever));
    CHECK(opens(resources.node_resource(6)) == (second_edge_confirmed ? junction_opens + 10'000 : kForever));
    CHECK(opens(resources.node_resource(7)) == kForever);
    CHECK(opens(resources.node_resource(8)) == kForever);

    constexpr std::array candidate_edges{0U, 1U};
    const auto wait = forecast.waiting_time(*table, now, 1, candidate_edges);
    if (second_edge_confirmed) {
        REQUIRE(wait);
        CHECK(*wait == junction_opens - now);
    } else {
        CHECK_FALSE(wait);
    }
}
