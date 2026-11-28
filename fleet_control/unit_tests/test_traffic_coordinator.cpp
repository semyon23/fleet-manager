#include <catch2/catch_test_macros.hpp>

#include <array>
#include <limits>
#include <queue>
#include <set>
#include <stdexcept>
#include <vector>

#include "traffic/TrafficCoordinator.hpp"

namespace {
using namespace traffic;

Graph graph(std::uint32_t count) {
    Graph g;
    g.map_id = "coordination-test";
    g.version = 1;
    for (std::uint32_t i = 0; i < count; ++i) {
        GraphNode n;
        n.id = std::to_string(i);
        g.nodes.push_back(n);
    }
    return g;
}

void edge(Graph& g, std::uint32_t from, std::uint32_t to) {
    GraphEdge e;
    e.id = std::to_string(g.edges.size());
    e.from = from;
    e.to = to;
    e.length = 1;
    g.edges.push_back(e);
}

Graph crossing() {
    auto g = graph(5);
    edge(g, 0, 2); edge(g, 2, 3);
    edge(g, 1, 2); edge(g, 2, 4);
    return g;
}

CoordinationRequest request(
    RobotId robot, std::uint32_t from, std::uint32_t goal) {

    CoordinationRequest r;
    r.robot = robot;
    r.from = from;
    r.goals = {goal};
    r.latest_arrival = 100'000;
    return r;
}

void hold(ReservationTable& t, RobotId robot, std::uint32_t node) {
    const std::vector<TimedReservation> p = {
        {t.resources().node_resource(node), {0, kForever}}};
    REQUIRE_FALSE(t.try_replace(robot, p));
}

void same(const ReservationTable& a, const ReservationTable& b) {
    for (ResourceId id = 0; id < a.resources().size(); ++id) {
        CHECK(a.safe_intervals(id, {0, kForever}) ==
              b.safe_intervals(id, {0, kForever}));
        for (RobotId robot : {1, 2, 99}) {
            CHECK(a.safe_intervals(id, {0, kForever}, robot) ==
                  b.safe_intervals(id, {0, kForever}, robot));
        }
    }
}

void compatible(const Graph& g, const CoordinationResult& result) {
    ReservationTable check{ResourceMap{g}};
    for (const auto& plan : result.plans) {
        CHECK(plan.path.status == SippStatus::Found);
        REQUIRE_FALSE(check.try_replace(plan.robot, plan.path.reservations));
    }
}
} // namespace

TEST_CASE("coordinator: crossing has compatible plans", "[traffic-coordinator]") {
    auto g = crossing();
    ReservationTable t{ResourceMap{g}};
    hold(t, 1, 0); hold(t, 2, 1);
    TrafficCoordinator c(g, 1);
    const std::vector requests = {request(1, 0, 3), request(2, 1, 4)};

    auto result = c.replan(t, 0, requests);

    REQUIRE(result.status == CoordinationStatus::Accepted);
    REQUIRE(result.plans.size() == 2);
    CHECK(result.attempts == 1);
    CHECK(result.plans[0].path.visits.back().arrival == 2000);
    CHECK(result.plans[1].path.visits.back().arrival == 2001);
    compatible(g, result);
}

TEST_CASE("coordinator: priority aging and deterministic ties", "[traffic-coordinator]") {
    auto g = crossing();
    ReservationTable t{ResourceMap{g}};
    TrafficCoordinator c(g, 1);
    std::vector requests = {request(2, 1, 4), request(1, 0, 3)};
    Time now = 0;
    RobotId first = 1;

    SECTION("robot id tie") {}
    SECTION("mission priority") {
        requests[0].priority = 3;
        first = 2;
    }
    SECTION("older waiting") {
        now = 100;
        requests[1].waiting_since = 10;
        first = 2;
    }
    SECTION("aging overtakes fresh critical mission") {
        now = 120'000;
        requests[0].priority = 0;
        requests[1].priority = 3;
        requests[1].waiting_since = now;
        for (auto& r : requests) r.latest_arrival = now + 10'000;
        first = 2;
    }

    auto result = c.replan(t, now, requests);

    REQUIRE(result.status == CoordinationStatus::Accepted);
    CHECK(result.plans.front().robot == first);
}

TEST_CASE("coordinator: failed robot moves ahead of blocking goal", "[traffic-coordinator]") {
    auto g = graph(4);
    edge(g, 0, 2); edge(g, 1, 2); edge(g, 2, 3);
    ReservationTable t{ResourceMap{g}};
    TrafficCoordinator c(g, 1);
    const std::vector requests = {request(1, 0, 2), request(2, 1, 3)};

    auto result = c.replan(t, 0, requests);

    REQUIRE(result.status == CoordinationStatus::Accepted);
    CHECK(result.attempts == 2);
    CHECK(result.plans.front().robot == 2);
    CHECK_FALSE(result.blocked_robot);
    CHECK_FALSE(result.search_status);
    compatible(g, result);
}

TEST_CASE("coordinator: unplanned robot occupies its start", "[traffic-coordinator]") {
    auto g = graph(3);
    edge(g, 0, 1); edge(g, 1, 2);
    ReservationTable t{ResourceMap{g}};
    TrafficCoordinator c(g, 1);
    const std::vector requests = {request(1, 0, 1), request(2, 1, 2)};

    auto result = c.replan(t, 0, requests);

    REQUIRE(result.status == CoordinationStatus::Accepted);
    CHECK(result.attempts == 2);
    CHECK(result.plans.front().robot == 2);
    compatible(g, result);
}

TEST_CASE("coordinator: impossible swap preserves every old reservation", "[traffic-coordinator]") {
    auto g = graph(2);
    edge(g, 0, 1); edge(g, 1, 0);
    ReservationTable t{ResourceMap{g}};
    hold(t, 1, 0); hold(t, 2, 1);
    const auto before = t;
    TrafficCoordinator c(g, 1);
    const std::vector requests = {request(1, 0, 1), request(2, 1, 0)};

    auto result = c.replan(t, 0, requests);

    CHECK(result.status == CoordinationStatus::NoPlanFound);
    CHECK(result.attempts == 2);
    CHECK(result.plans.empty());
    same(t, before);
}

TEST_CASE("coordinator: budgets roll back partial success", "[traffic-coordinator]") {
    auto g = graph(4);
    edge(g, 0, 2); edge(g, 1, 2); edge(g, 2, 3);
    ReservationTable t{ResourceMap{g}};
    hold(t, 1, 0); hold(t, 2, 1);
    const auto before = t;
    TrafficCoordinator c(g, 1);
    const std::vector requests = {request(1, 0, 2), request(2, 1, 3)};
    CoordinationLimits limits;

    SECTION("attempt budget") { limits.max_attempts = 1; }
    SECTION("search budget") { limits.max_expansions = 1; }
    SECTION("total budget across successful searches") {
        limits.max_expansions = 2;
    }

    auto result = c.replan(t, 0, requests, limits);

    CHECK(result.status == CoordinationStatus::BudgetExhausted);
    CHECK(result.expanded <= limits.max_expansions);
    CHECK(result.plans.empty());
    same(t, before);
}

TEST_CASE("coordinator: stationary outsiders remain obstacles", "[traffic-coordinator]") {
    auto g = graph(3);
    edge(g, 0, 1); edge(g, 1, 2);
    ReservationTable t{ResourceMap{g}};
    hold(t, 1, 0); hold(t, 99, 1);
    const auto before = t;
    TrafficCoordinator c(g, 1);
    const std::vector requests = {request(1, 0, 2)};

    auto result = c.replan(t, 0, requests);

    CHECK(result.status == CoordinationStatus::NoPlanFound);
    same(t, before);
}

TEST_CASE("coordinator: SIPP finds a detour around outsider", "[traffic-coordinator]") {
    auto g = graph(4);
    edge(g, 0, 1); edge(g, 1, 2);
    edge(g, 0, 3); edge(g, 3, 2);
    ReservationTable t{ResourceMap{g}};
    hold(t, 99, 1);
    TrafficCoordinator c(g, 1);
    const std::vector requests = {request(1, 0, 2)};

    auto result = c.replan(t, 0, requests);

    REQUIRE(result.status == CoordinationStatus::Accepted);
    REQUIRE(result.plans[0].path.visits.size() == 3);
    CHECK(result.plans[0].path.visits[1].node == 3);
    CHECK(t.safe_intervals(
        t.resources().node_resource(1), {0, kForever}).empty());
}

TEST_CASE("coordinator: conflicting start never changes table", "[traffic-coordinator]") {
    auto g = crossing();
    ReservationTable t{ResourceMap{g}};
    std::vector requests = {request(1, 0, 3), request(2, 1, 4)};

    SECTION("same start") { requests[1].from = 0; }
    SECTION("external robot occupies start") { hold(t, 99, 0); }
    SECTION("external forecast later occupies start") {
        const std::vector<TimedReservation> p = {{0, {5000, 6000}}};
        REQUIRE_FALSE(t.try_replace(99, p));
    }

    const auto before = t;
    TrafficCoordinator c(g, 1);
    auto result = c.replan(t, 0, requests);

    CHECK(result.status == CoordinationStatus::StartConflict);
    CHECK(result.conflict.has_value());
    CHECK(result.attempts == 0);
    same(t, before);
}

TEST_CASE("coordinator: validates all requests before changing table", "[traffic-coordinator]") {
    auto g = crossing();
    ReservationTable t{ResourceMap{g}};
    hold(t, 1, 0);
    const auto before = t;
    TrafficCoordinator c(g, 1);
    std::vector requests = {request(1, 0, 3), request(2, 1, 4)};
    CoordinationLimits limits;

    SECTION("duplicate robot") { requests[1].robot = 1; }
    SECTION("invalid priority") { requests[1].priority = 4; }
    SECTION("future waiting timestamp") { requests[1].waiting_since = 1; }
    SECTION("negative waiting timestamp") { requests[1].waiting_since = -1; }
    SECTION("missing goal") { requests[1].goals.clear(); }
    SECTION("invalid deadline") { requests[1].latest_arrival = kForever; }
    SECTION("invalid aging period") { limits.aging_period = 0; }
    SECTION("zero attempts") { limits.max_attempts = 0; }
    SECTION("zero expansions") { limits.max_expansions = 0; }

    CHECK_THROWS_AS(
        c.replan(t, 0, requests, limits), std::invalid_argument);
    same(t, before);
}

TEST_CASE("coordinator: map and node validation", "[traffic-coordinator]") {
    auto g = crossing();
    TrafficCoordinator c(g, 1);
    std::vector requests = {request(1, 0, 3)};

    SECTION("map version") {
        ++g.version;
        ReservationTable t{ResourceMap{g}};
        CHECK_THROWS_AS(
            c.replan(t, 0, requests), std::invalid_argument);
    }
    SECTION("start outside graph") {
        ReservationTable t{ResourceMap{g}};
        requests[0].from = 100;
        CHECK_THROWS_AS(
            c.replan(t, 0, requests), std::out_of_range);
    }
    SECTION("goal outside graph") {
        ReservationTable t{ResourceMap{g}};
        requests[0].goals = {100};
        CHECK_THROWS_AS(
            c.replan(t, 0, requests), std::out_of_range);
    }
}

TEST_CASE("coordinator: empty group and extreme valid time", "[traffic-coordinator]") {
    auto g = graph(1);
    ReservationTable t{ResourceMap{g}};
    TrafficCoordinator c(g, 1);

    SECTION("empty group") {
        auto result = c.replan(t, 0, {});
        CHECK(result.status == CoordinationStatus::Accepted);
        CHECK(result.expanded == 0);
    }
    SECTION("aging score does not overflow") {
        auto r = request(1, 0, 0);
        r.priority = 3;
        r.latest_arrival = kForever - 1;
        const std::vector requests = {r};
        CoordinationLimits limits;
        limits.aging_period = 1;

        auto result = c.replan(t, kForever - 1, requests, limits);

        REQUIRE(result.status == CoordinationStatus::Accepted);
        CHECK(result.plans[0].path.visits.front().arrival == kForever - 1);
    }
}

namespace {
using Positions = std::array<std::uint32_t, 2>;
constexpr Positions start{0, 2};
constexpr Positions goal{2, 0};

Graph corridor(bool with_pocket) {
    auto g = graph(with_pocket ? 4 : 3);
    edge(g, 0, 1);
    edge(g, 1, 0);
    edge(g, 1, 2);
    edge(g, 2, 1);
    if (with_pocket) {
        edge(g, 1, 3);
        edge(g, 3, 1);
    }
    return g;
}

// Независимый эталон для маленькой карты. За ход один робот
// проезжает по одному ребру, второй остаётся на месте.
bool can_exchange(const Graph& g) {
    std::set<Positions> seen{start};
    std::queue<Positions> pending;
    pending.push(start);
    while (!pending.empty()) {
        const auto current = pending.front();
        pending.pop();
        if (current == goal) return true;

        for (std::size_t robot = 0; robot < current.size(); ++robot) {
            for (const auto& e : g.edges) {
                if (e.from != current[robot] || e.to == current[1 - robot]) continue;
                auto next = current;
                next[robot] = e.to;
                if (seen.insert(next).second) pending.push(next);
            }
        }
    }
    return false;
}

auto exchange_requests() {
    return std::array{request(1, start[0], goal[0]),
                      request(2, start[1], goal[1])};
}

// Восстанавливаем занятость из реальных узлов и времени в ответе.
// Так поймаем и план с пропущенным резервом, и встречный въезд на ребро.
void check_exchange(const Graph& g, const CoordinationResult& result,
                    const std::array<CoordinationRequest, 2>& requests,
                    const ReservationTable& outside, const ReservationTable& committed) {
    REQUIRE(result.plans.size() == 2);
    auto replay = outside;
    std::set<RobotId> robots;
    for (const auto& plan : result.plans) {
        CAPTURE(plan.robot);
        REQUIRE((plan.robot == 1 || plan.robot == 2));
        REQUIRE(robots.insert(plan.robot).second);
        const auto index = plan.robot - 1;
        const auto& path = plan.path;
        REQUIRE(path.status == SippStatus::Found);
        REQUIRE(path.visits.size() == path.edges.size() + 1);
        REQUIRE(path.visits.front().node == start[index]);
        REQUIRE(path.visits.front().arrival == 0);
        REQUIRE(path.visits.back().node == goal[index]);
        REQUIRE(path.visits.back().arrival <= requests[index].latest_arrival);
        REQUIRE(path.visits.back().departure == kForever);

        std::vector<TimedReservation> occupied;
        for (std::size_t i = 0; i < path.visits.size(); ++i) {
            const auto& v = path.visits[i];
            REQUIRE(v.node < g.nodes.size());
            REQUIRE(v.arrival <= v.departure);
            const auto node = replay.resources().node_resource(v.node);
            if (i == path.edges.size()) {
                occupied.push_back({node, {v.arrival, kForever}});
                break;
            }
            const auto& next = path.visits[i + 1];
            REQUIRE(path.edges[i] < g.edges.size());
            const auto& e = g.edges[path.edges[i]];
            REQUIRE(e.from == v.node);
            REQUIRE(e.to == next.node);
            // Все проезды по 1 м, скорость на тестовой карте 1 м/с.
            REQUIRE(v.departure < next.arrival);
            REQUIRE(next.arrival - v.departure >= 1000);
            occupied.push_back({node, {v.arrival, v.departure + 1}});
            occupied.push_back({replay.resources().lane_resource(path.edges[i]),
                                {v.departure, next.arrival}});
        }
        REQUIRE_FALSE(replay.try_replace(plan.robot, occupied));
    }
    same(replay, committed);
}
} // namespace

TEST_CASE("corridor: a passing pocket permits an endpoint exchange",
          "[traffic-coordinator][traffic-corridor][with-pocket]") {
    const auto g = corridor(true);
    REQUIRE(can_exchange(g));

    ReservationTable outside{ResourceMap{g}};
    auto requests = exchange_requests();
    SECTION("pocket is free") {}
    SECTION("pocket opens later and the two deadlines differ") {
        const std::array held{
            TimedReservation{outside.resources().node_resource(3), {0, 12'000}}
        };
        REQUIRE_FALSE(outside.try_replace(99, held));
        requests[0].latest_arrival = 18'000;
        requests[1].latest_arrival = 15'000;
    }

    auto table = outside;
    hold(table, 1, start[0]);
    hold(table, 2, start[1]);
    TrafficCoordinator coordinator(g, 1.0);
    const auto result = coordinator.replan(table, 0, requests);

    REQUIRE(result.status == CoordinationStatus::Accepted);
    check_exchange(g, result, requests, outside, table);
}

TEST_CASE("corridor: without a passing pocket both starts remain protected",
          "[traffic-coordinator][traffic-corridor][without-pocket]") {
    const auto g = corridor(false);
    REQUIRE_FALSE(can_exchange(g));

    ReservationTable table{ResourceMap{g}};
    hold(table, 1, start[0]);
    hold(table, 2, start[1]);
    const auto before = table;
    TrafficCoordinator coordinator(g, 1.0);
    const auto result = coordinator.replan(table, 0, exchange_requests());

    REQUIRE(result.status == CoordinationStatus::NoPlanFound);
    REQUIRE(result.plans.empty());
    same(table, before);
}

TEST_CASE("corridor: a failed pair search keeps the original forecasts",
          "[traffic-coordinator][traffic-corridor]") {
    const auto g = corridor(true);
    ReservationTable table{ResourceMap{g}};
    hold(table, 1, start[0]);
    hold(table, 2, start[1]);
    CoordinationLimits limits;
    auto expected = CoordinationStatus::NoPlanFound;
    SECTION("another robot stays in the pocket") {
        hold(table, 99, 3);
    }
    SECTION("the joint search uses the remaining expansion budget") {
        // Оба одиночных порядка успевают завершиться. Остатка
        // хватает на начало совместного поиска и меньше полного разъезда.
        limits.max_expansions = 8;
        expected = CoordinationStatus::BudgetExhausted;
    }
    const auto before = table;
    TrafficCoordinator coordinator(g, 1.0);
    const auto result = coordinator.replan(table, 0, exchange_requests(), limits);

    CHECK(result.status == expected);
    CHECK(result.expanded <= limits.max_expansions);
    CHECK(result.plans.empty());
    same(table, before);
}
