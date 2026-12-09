#include <catch2/catch_test_macros.hpp>

#include "fms_types.pb.h"
#include "missions/WorkPoint.hpp"

#include <array>

namespace {

Mission job(std::string id, std::int64_t created) {
    Mission mission;
    mission.id = std::move(id);
    mission.name = mission.id;
    mission.map_id = "warehouse";
    mission.steps.push_back({"X"});
    mission.step_states.resize(1);
    mission.created_at_ms = mission.updated_at_ms = created;
    return mission;
}

MissionStep action_at(std::string node, const char* action, const char* load) {
    return {std::move(node), {{{"actionType", action},
        {"actionParameters", {{{"key", "loadId"}, {"value", load}}}}}}};
}

} // namespace

TEST_CASE("Three robots can approach one destination and arrive in queue order", "[work-point]") {
    auto first = job("first", 10);
    auto second = job("second", 20);
    auto third = job("third", 30);
    const std::array active{&third, &first, &second};

    // Сначала закрепляем робота за головой очереди, даже если другому ехать ближе.
    CHECK_FALSE(work_point::can_assign_move(second, active));
    first.state = "ASSIGNED";
    CHECK(work_point::can_assign_move(second, active));
    second.state = "ASSIGNED";
    CHECK(work_point::can_assign_move(third, active));
    third.state = "ASSIGNED";

    // Все трое уже назначены. Въезд в общую точку остаётся последовательным.
    CHECK(work_point::move_turn(first, active, false));
    CHECK_FALSE(work_point::move_turn(second, active, false));
    CHECK_FALSE(work_point::move_turn(third, active, false));
    first.state = "COMPLETED";
    CHECK(work_point::move_turn(second, active, false));
    CHECK_FALSE(work_point::move_turn(third, active, false));
    second.state = "COMPLETED";
    CHECK(work_point::move_turn(third, active, false));
}

TEST_CASE("An issued arrival keeps its turn when a late priority mission arrives", "[work-point]") {
    auto first = job("first", 10);
    auto urgent = job("urgent", 50);
    urgent.priority = 3;
    const std::array active{&first, &urgent};
    first.state = "RUNNING";
    CHECK(work_point::move_turn(first, active, false)); // Новая заявка ещё ждёт робота.
    urgent.state = "ASSIGNED";
    CHECK_FALSE(work_point::move_turn(first, active, false));
    CHECK(work_point::move_turn(first, active, true));
    urgent.map_id = "another-map";
    CHECK(work_point::move_turn(first, active, false));
}

TEST_CASE("A parked robot can serve a new visit after the previous queue", "[work-point]") {
    // Эта запись восстанавливается из подтверждённой завершённой миссии.
    const work_point::Visit last{"warehouse", "X", 30};
    auto queued = job("queued", 20);
    CHECK(work_point::already_served(queued, 0, &last));
    CHECK_FALSE(work_point::already_served(job("later", 40), 0, &last));
    const std::array active{&queued};
    CHECK(work_point::already_served(job("later", 40), 0, &last, active));
    queued.steps.front().node_id = "Y";
    CHECK_FALSE(work_point::already_served(queued, 0, &last));
    CHECK_FALSE(work_point::already_served(queued, 0, nullptr));
}

TEST_CASE("Handoff requires a confirmed drop for the same load and point", "[work-point]") {
    auto sender = job("sender", 10);
    auto receiver = job("receiver", 20);
    sender.steps.front() = action_at("X", "drop", "pallet-01");
    receiver.steps.front() = action_at("X", "pick", "pallet-01");
    receiver.steps.front().after_drop_mission_id = sender.id;

    // Перед перезапуском и после него это ссылка на ту же выгрузку.
    CHECK(work_point::drop_source(mission_from_json(mission_json(receiver)).steps.front()) == sender.id);
    CHECK(work_point::supplies(sender, receiver, 0, false));
    CHECK_FALSE(work_point::supplies(sender, receiver, 0, true));
    sender.step_states.front().state = "COMPLETED";
    sender.step_states.front().actions = {{{"actionType", "drop"}, {"status", "FAILED"}}};
    CHECK_FALSE(work_point::supplies(sender, receiver, 0, true));
    sender.step_states.front().actions.front()["status"] = "FINISHED";
    CHECK(work_point::supplies(sender, receiver, 0, true));
    receiver.steps.front() = action_at("X", "pick", "pallet-02");
    CHECK_FALSE(work_point::supplies(sender, receiver, 0, true));
    receiver.steps.front() = action_at("Y", "pick", "pallet-01");
    CHECK_FALSE(work_point::supplies(sender, receiver, 0, true));
}

TEST_CASE("Load actions use the robot's cargo and declared load slots", "[work-point]") {
    auto pick = job("pick", 10);
    auto drop = job("drop", 20);
    pick.steps.front() = action_at("X", "pick", "pallet-01");
    drop.steps.front() = action_at("X", "drop", "pallet-01");
    fms::v1::RobotStatus robot;
    robot.set_load_slots(0);
    CHECK_FALSE(work_point::load_fits(pick, robot));
    robot.set_load_slots(1);
    CHECK(work_point::load_fits(pick, robot));
    CHECK_FALSE(work_point::load_fits(drop, robot));
    robot.add_loads()->set_load_id("pallet-02");
    CHECK_FALSE(work_point::load_fits(drop, robot));
    robot.mutable_loads(0)->set_load_id("pallet-01");
    CHECK(work_point::load_fits(drop, robot));
    CHECK_FALSE(work_point::load_fits(pick, robot));
    robot.set_load_slots(2);
    CHECK(work_point::load_fits(pick, robot));
    robot.clear_loads();
    pick.steps.push_back(drop.steps.front());
    CHECK(work_point::load_fits(pick, robot));
}

TEST_CASE("A departure uses the nearest free parking spot while preserving the entrance", "[work-point]") {
    constexpr std::uint32_t point = 0, entrance = 1, approach = 2, near = 3, far = 4;
    Graph graph;
    graph.nodes.resize(5);
    const auto road = [&](std::uint32_t from, std::uint32_t to, double meters) {
        graph.edges.push_back({std::to_string(graph.edges.size()), from, to, meters});
        graph.edges.push_back({std::to_string(graph.edges.size()), to, from, meters});
    };
    road(point, entrance, 1);
    road(entrance, approach, 1);
    road(entrance, near, 1);
    road(entrance, far, 2);
    routing::Router router(graph, 1);
    traffic::GrantWindow window(graph, 1);
    const std::array goals{point, approach};

    const auto closest = work_point::departure(graph, router, window, point, {}, goals, {});
    REQUIRE(closest);
    const std::vector<std::uint32_t> expected{point, entrance, near};
    CHECK(closest->nodes == expected);

    const std::array continuation{traffic::ParkingContinuation{entrance, near}};
    const auto other = work_point::departure(graph, router, window, point, {}, goals, continuation);
    REQUIRE(other);
    CHECK(other->nodes.back() == far);

    const std::array occupied{entrance};
    CHECK_FALSE(work_point::departure(graph, router, window, point, occupied, goals, {}));

    // Даже после FINISHED погрузке нужен подтверждённый выезд из кармана.
    const std::array arrivals{point};
    CHECK_FALSE(work_point::approach_cleared(window, arrivals, point, {}));
    CHECK_FALSE(work_point::approach_cleared(window, arrivals, entrance, {}));
    CHECK_FALSE(work_point::approach_cleared(window, arrivals, near, occupied));
    CHECK(work_point::approach_cleared(window, arrivals, near, {}));
}
