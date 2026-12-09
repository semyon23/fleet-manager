#include <catch2/catch_test_macros.hpp>

#include "assignment/ReadyMissionPair.hpp"
#include "assignment/ReadyMissionSelection.hpp"
#include "traffic/AssignmentTraffic.hpp"

#include <algorithm>
#include <array>
#include <chrono>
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
    bool clear = true;
};

struct PairEstimate {
    std::size_t robot_index;
    std::optional<double> seconds;
    bool clear = true;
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
    bool protect_oldest = false;
    bool counts = false;

    SECTION("a pickup where the robot just finished wins") {
        // Как в случае №11 на n067, до новой погрузки ехать 0 м.
        newer.steps.front().node_id = "S";
        expected = 1;
        seconds = 0.0;
        counts = true;
    }
    SECTION("an occupied exit makes the free branch preferable") {
        occupants.push_back({"B", "warehouse", "X", true, false});
        expected = 1;
        seconds = 7.0;
    }
    SECTION("a protected job with a clear path goes before the local pickup") {
        newer.steps.front().node_id = "S";
        protect_oldest = true;
        seconds = 2.0;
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
    const auto [selected, result, counted] = assignment::select_ready_mission(queue, protect_oldest,
        [&](const Mission& mission, double, bool clear_only) {
            const auto target = graph.find_node(mission.steps.front().node_id);
            REQUIRE(target);
            return snapshot.assess(router, "A", 0, graph.arrival_nodes(*target), clear_only);
        });
    REQUIRE(result);
    CHECK(selected == expected);
    CHECK(result->seconds == seconds);
    CHECK(counted == counts);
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

    const auto [selected, result, counted] = assignment::select_ready_mission(queue, false,
        [&](const Mission& mission, double, bool) -> std::optional<Estimate> {
            return Estimate{&mission == &old ? 20.0 : alternative_eta};
        });
    REQUIRE(result);
    CHECK(selected == expected);
    CHECK(counted == (expected != 0));
}

TEST_CASE("Ready mission selection bounds route search in a large queue", "[ready-missions]") {
    std::array<Mission, assignment::kReadyMissionWindow + 1> jobs;
    std::array<Mission*, assignment::kReadyMissionWindow + 1> queue{};
    for (std::size_t i = 0; i < jobs.size(); ++i) queue[i] = &jobs[i];

    std::vector<double> limits;
    const auto [selected, result, counted] = assignment::select_ready_mission(queue, false,
        [&](const Mission& mission, double limit, bool) -> std::optional<Estimate> {
            limits.push_back(limit);
            if (&mission == &jobs[1]) return std::nullopt; // Маршрута к этой цели пока нет.
            return Estimate{&mission == &jobs.back() ? 0.0 : 20.0};
        });
    REQUIRE(result);
    CHECK(selected == 0);
    CHECK_FALSE(counted);
    REQUIRE(limits.size() == assignment::kReadyMissionWindow);
    CHECK(limits[1] == 20.0);
}

TEST_CASE("Only an overtake with an open approach earns the next turn", "[ready-missions][ready-mission-seniority]") {
    auto old = job("old", "P", 1'000);
    auto newer = job("new", "S", 1'010);
    std::array queue{&old, &newer};
    bool exit_open = false;
    const auto evaluate = [&](const Mission& mission, double, bool clear_only) -> std::optional<Estimate> {
        if (&mission != &old) return Estimate{0.0, true};
        // Быстрый путь старшей занимает 6 с с учётом прогноза. Свободный
        // объезд занимает 12 с и появляется только после освобождения выезда.
        if (!clear_only) return Estimate{6.0, false};
        if (exit_open) return Estimate{12.0, true};
        return std::nullopt;
    };

    const auto blocked = assignment::select_ready_mission(queue, false, evaluate);
    CHECK(blocked.offset == 1);
    CHECK_FALSE(blocked.counted_overtake);

    exit_open = true;
    const auto first = assignment::select_ready_mission(queue, false, evaluate);
    CHECK(first.offset == 1);
    REQUIRE(first.counted_overtake);

    exit_open = false;
    const auto blocked_again = assignment::select_ready_mission(queue, first.counted_overtake, evaluate);
    CHECK(blocked_again.offset == 1);
    CHECK_FALSE(blocked_again.counted_overtake);

    // У старшей остаётся приоритет, пока она ждёт освобождения пути.
    exit_open = true;
    const auto released = assignment::select_ready_mission(queue, first.counted_overtake, evaluate);
    REQUIRE(released.candidate);
    CHECK(released.offset == 0);
    CHECK(released.candidate->clear);
    CHECK(released.candidate->seconds == 12.0);
    CHECK_FALSE(released.counted_overtake);
}

TEST_CASE("Close robot releases share a fixed assignment deadline", "[ready-mission-pair]") {
    using namespace std::chrono_literals;
    const assignment::ReadyPairClock::time_point first{};
    const auto deadline = assignment::ready_pair_deadline(first, first, true);
    REQUIRE(deadline);
    CHECK(*deadline == first + 500ms);
    // Интервал между возможностями назначения из заезда v10.
    CHECK(assignment::ready_pair_deadline(first, first + 408ms, true) == deadline);
    CHECK_FALSE(assignment::ready_pair_deadline(first, first + 500ms, true));
    CHECK_FALSE(assignment::ready_pair_deadline(first, first, false));
}

TEST_CASE("Two idle robots take the oldest job and a local pickup together", "[ready-mission-pair]") {
    auto old = job("8", "n065", 1'000);
    auto intermediate = job("10", "n059", 1'010);
    auto local_a = job("11", "n067", 1'011);
    auto local_b = job("12", "n061", 1'012);
    std::array queue{&old, &intermediate, &local_a, &local_b};
    // Свободные подходы из кадра v10 для AMR 03 и AMR 06. Пустая
    // оценка означает, что весь путь к погрузке сейчас занят.
    const std::array<std::array<std::optional<double>, 4>, 2> approaches{{
        {33.223, std::nullopt, 0.0, std::nullopt},
        {52.913, std::nullopt, std::nullopt, 0.0},
    }};
    const auto evaluate = [&](const Mission& mission, std::size_t robot, double limit)
        -> std::optional<PairEstimate> {
        const auto offset = static_cast<std::size_t>(std::find(queue.begin(), queue.end(), &mission) - queue.begin());
        const auto seconds = approaches[robot][offset];
        if (!seconds || *seconds >= limit) return std::nullopt;
        return PairEstimate{robot, seconds};
    };
    const auto protected_job = [&](const Mission& mission) { return &mission == &old; };
    const auto cohort = assignment::ready_pair_cohort(queue);
    const auto pair = assignment::select_ready_pair(cohort, {0, 1}, evaluate, protected_job);
    REQUIRE(pair);
    CHECK(pair->first.robot_index == 0);
    CHECK(pair->second_robot == 1);
    REQUIRE(pair->second_offset == 3);
    CHECK(cohort[pair->second_offset]->id == "12");
    CHECK(old.state == "QUEUED");

    const auto rechecked = assignment::select_ready_partner(cohort.subspan(1), 1, evaluate, protected_job);
    REQUIRE(rechecked);
    CHECK(rechecked->offset == 2);
    CHECK_FALSE(rechecked->overtaken); // У №10 и №11 сейчас нет свободного подхода.

    const auto blocked_after_first = assignment::select_ready_partner(cohort.subspan(1), 1,
        [&](const Mission& mission, std::size_t robot, double limit) -> std::optional<PairEstimate> {
            if (&mission == &local_b) return std::nullopt;
            return evaluate(mission, robot, limit);
        }, protected_job);
    CHECK_FALSE(blocked_after_first);
}

TEST_CASE("A protected ready job keeps the second place in a pair", "[ready-mission-pair]") {
    auto first = job("first", "P", 1'000);
    auto older = job("older", "Q", 1'010);
    auto local = job("local", "R", 1'011);
    std::array queue{&first, &older, &local};
    bool older_clear = true;
    bool local_clear = true;
    std::size_t expected = 1;

    SECTION("a free protected approach keeps priority") {}
    SECTION("a blocked protected approach leaves room for the local job") {
        older_clear = false;
        expected = 2;
    }
    SECTION("no second clear approach leaves assignment to the ordinary loop") {
        older_clear = local_clear = false;
        expected = 0;
    }

    const auto pair = assignment::select_ready_pair(assignment::ready_pair_cohort(queue), {0, 1},
        [&](const Mission& mission, std::size_t robot, double limit) -> std::optional<PairEstimate> {
            if ((robot == 0) != (&mission == &first)) return std::nullopt;
            const double seconds = &mission == &local ? 0.0 : 10.0;
            if (seconds >= limit) return std::nullopt;
            // Даже известное ожидание здесь не считается свободным подъездом.
            const bool clear = &mission == &first || (&mission == &older ? older_clear : local_clear);
            return PairEstimate{robot, seconds, clear};
        }, [&](const Mission& mission) { return &mission == &older; });
    if (expected == 0) {
        CHECK_FALSE(pair);
    } else {
        REQUIRE(pair);
        CHECK(pair->second_offset == expected);
    }
}

TEST_CASE("Joint assignment keeps the bounds of the ready queue", "[ready-mission-pair]") {
    std::array<Mission, assignment::kReadyMissionWindow + 1> jobs;
    std::array<Mission*, assignment::kReadyMissionWindow + 1> queue{};
    for (std::size_t i = 0; i < jobs.size(); ++i) {
        jobs[i] = job("job" + std::to_string(i), "P", 1'000);
        queue[i] = &jobs[i];
    }
    std::size_t expected = assignment::kReadyMissionWindow;
    SECTION("the search uses the existing queue limit") {}
    SECTION("a priority change ends the cohort") {
        jobs[0].priority = 2;
        expected = 1;
    }
    SECTION("a different map ends the cohort") {
        jobs[1].map_id = "other";
        expected = 1;
    }
    SECTION("a requested robot keeps its place") {
        jobs[1].requested_robot_id = "A";
        expected = 1;
    }
    SECTION("a later batch keeps its place") {
        jobs[1].created_at_ms += assignment::kReadyMissionAgeGapMs + 1;
        expected = 1;
    }
    CHECK(assignment::ready_pair_cohort(queue).size() == expected);
}
