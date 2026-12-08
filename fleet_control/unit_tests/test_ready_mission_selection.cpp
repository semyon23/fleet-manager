#include <catch2/catch_test_macros.hpp>

#include "assignment/ReadyMissionSelection.hpp"
#include "traffic/AssignmentTraffic.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

Mission job(std::string id, std::string pickup, std::int64_t created_at) {
    return Mission{.id = std::move(id), .map_id = "warehouse",
                   .steps = {{std::move(pickup)}}, .created_at_ms = created_at};
}

struct Estimate {
    std::optional<double> seconds;
};

}  // namespace

TEST_CASE("Ready missions prefer a short approach with a known ETA", "[ready-missions]") {
    Graph graph;
    graph.map_id = "warehouse";
    graph.version = 1;
    graph.nodes = {{"S"}, {"X"}, {"P"}, {"Q"}};
    for (std::uint32_t i = 0; i < graph.nodes.size(); ++i) graph.node_index.emplace(graph.nodes[i].id, i);
    graph.edges = {{"SX", 0, 1, 1}, {"XP", 1, 2, 1}, {"SQ", 0, 3, 7}};
    std::vector<traffic::TrafficOccupant> occupants{{"A", "warehouse", "S", true, false}};
    auto old = job("old", "P", 1'000);
    auto newer = job("new", "Q", 1'010);
    std::size_t expected = 0;
    std::optional<double> seconds;

    SECTION("a pickup where the robot just finished wins") {
        // Как в случае №11 на n067, до новой погрузки ехать 0 м.
        newer.steps.front().node_id = "S";
        expected = 1;
        seconds = 0.0;
    }
    SECTION("an occupied exit makes the free branch preferable") {
        occupants.push_back({"B", "warehouse", "X", true, false});
        expected = 1;
        seconds = 7.0;
    }
    SECTION("when the exit is free the original short route wins") {
        seconds = 2.0;
    }
    SECTION("two unknown waits preserve the original choice") {
        occupants.push_back({"B", "warehouse", "X", true, false});
        occupants.push_back({"C", "warehouse", "Q", true, false});
    }

    routing::Router router(graph, 1.0);
    const traffic::AssignmentTraffic snapshot(graph, occupants, {});
    std::array queue{&old, &newer};
    const auto [selected, result] = assignment::select_ready_mission(queue, [&](const Mission& mission, double) {
        const auto target = graph.find_node(mission.steps.front().node_id);
        REQUIRE(target);
        return snapshot.assess(router, "A", 0, graph.arrival_nodes(*target));
    });
    REQUIRE(result);
    CHECK(selected == expected);
    CHECK(result->seconds == seconds);
    CHECK(old.state == "QUEUED");
    CHECK(newer.state == "QUEUED");
}

TEST_CASE("Ready mission selection preserves priority and seniority", "[ready-missions]") {
    auto old = job("old", "P", 1'000);
    auto newer = job("new", "Q", 1'010);
    auto last = job("last", "S", 1'011);
    std::array queue{&old, &newer, &last};
    double alternative_eta = 0.0;
    std::size_t expected = 0;

    SECTION("a nearby automatic job from the same batch can go first") { expected = 1; }
    SECTION("a newer batch cannot overtake the old one") {
        newer.created_at_ms = old.created_at_ms + assignment::kReadyMissionAgeGapMs + 1;
        last.created_at_ms = newer.created_at_ms + 1;
    }
    SECTION("higher priority goes first") { old.priority = 2; }
    SECTION("an explicitly requested robot keeps the order of its mission") { newer.requested_robot_id = "A"; }
    SECTION("a head with a requested robot is evaluated on its own") { old.requested_robot_id = "A"; }
    SECTION("equal arrival times keep FIFO") { alternative_eta = 20.0; }

    const auto [selected, result] = assignment::select_ready_mission(queue,
        [&](const Mission& mission, double) -> std::optional<Estimate> {
            return Estimate{&mission == &old ? 20.0 : alternative_eta};
        });
    REQUIRE(result);
    CHECK(selected == expected);
}

TEST_CASE("Ready mission selection bounds route search in a large queue", "[ready-missions]") {
    std::array<Mission, assignment::kReadyMissionWindow + 1> jobs;
    std::array<Mission*, assignment::kReadyMissionWindow + 1> queue{};
    for (std::size_t i = 0; i < jobs.size(); ++i) queue[i] = &jobs[i];

    std::vector<double> limits;
    const auto [selected, result] = assignment::select_ready_mission(queue,
        [&](const Mission& mission, double limit) -> std::optional<Estimate> {
            limits.push_back(limit);
            if (&mission == &jobs[1]) return std::nullopt; // Маршрута к этой цели пока нет.
            return Estimate{&mission == &jobs.back() ? 0.0 : 20.0};
        });
    REQUIRE(result);
    CHECK(selected == 0);
    REQUIRE(limits.size() == assignment::kReadyMissionWindow);
    CHECK(limits[1] == 20.0);
}
