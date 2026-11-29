#include <catch2/catch_test_macros.hpp>

#include <limits>

#include "missions/ExtensionCommand.hpp"

namespace {

namespace dp = fms::dispatch::v1;
namespace fm = fms::v1;

fm::MoveProgress progress(
    std::uint32_t revision = 0,
    std::uint32_t confirmed = 0,
    std::uint32_t released = 2) {

    fm::MoveProgress result;
    result.set_revision(revision);
    result.set_confirmed_revision(confirmed);
    result.set_released_nodes(released);
    result.set_total_nodes(5);
    return result;
}

dp::ExtendMissionRequest request() {
    dp::ExtendMissionRequest r;
    r.set_mission_id("mission-1");
    r.set_move_node_id("s0");
    r.set_revision(1);
    r.set_released_nodes(4);
    return r;
}

} // namespace

TEST_CASE(
    "extension: dispatch acceptance is not robot confirmation",
    "[extension-command]") {

    ExtensionCommand c(request(), progress());

    CHECK(c.state() ==
          ExtensionCommand::State::DispatchPending);

    c.observe(progress(1, 0, 4));

    CHECK(c.state() ==
          ExtensionCommand::State::RobotPending);

    c.observe(progress(1, 1, 4));

    CHECK(c.state() ==
          ExtensionCommand::State::Confirmed);
}

TEST_CASE(
    "extension: lost reply preserves exact request",
    "[extension-command]") {

    const auto original = request();
    ExtensionCommand c(original, progress());

    // Отсутствие ответа не меняет состояние или команду.
    CHECK(c.request().SerializeAsString() ==
          original.SerializeAsString());

    c.observe(progress());

    CHECK(c.state() ==
          ExtensionCommand::State::DispatchPending);
    CHECK(c.request().SerializeAsString() ==
          original.SerializeAsString());

    c.observe(progress(1, 0, 4));

    CHECK(c.state() ==
          ExtensionCommand::State::RobotPending);
}

TEST_CASE(
    "extension: stream can confirm before RPC reply",
    "[extension-command]") {

    ExtensionCommand c(request(), progress());

    c.observe(progress(1, 1, 4));
    c.observe(progress(1, 0, 4));
    c.block("late RPC error");

    CHECK(c.state() ==
          ExtensionCommand::State::Confirmed);
}

TEST_CASE(
    "extension: old progress cannot undo dispatch acceptance",
    "[extension-command]") {

    ExtensionCommand c(request(), progress());

    c.observe(progress(1, 0, 4));
    c.observe(progress());

    CHECK(c.state() ==
          ExtensionCommand::State::RobotPending);
}

TEST_CASE(
    "extension: rejection blocks further changes",
    "[extension-command]") {

    ExtensionCommand c(request(), progress());

    auto rejected = progress(1, 0, 4);
    rejected.set_update_rejected("orderValidation");
    c.observe(rejected);

    CHECK(c.state() ==
          ExtensionCommand::State::Blocked);
    CHECK(c.reason() == "orderValidation");

    c.observe(progress(1, 1, 4));

    CHECK(c.state() ==
          ExtensionCommand::State::Blocked);
}

TEST_CASE(
    "extension: conflicting progress blocks command",
    "[extension-command]") {

    ExtensionCommand c(request(), progress());
    auto p = progress(1, 0, 4);

    SECTION("other revision") {
        p.set_revision(2);
    }
    SECTION("other base") {
        p.set_released_nodes(5);
    }
    SECTION("other route size") {
        p.set_total_nodes(6);
    }
    SECTION("impossible confirmation") {
        p.set_confirmed_revision(2);
    }

    c.observe(p);

    CHECK(c.state() ==
          ExtensionCommand::State::Blocked);
    CHECK_FALSE(c.reason().empty());
}

TEST_CASE(
    "extension: previous command must be confirmed",
    "[extension-command]") {

    auto r = request();
    auto p = progress();

    SECTION("pending previous") {
        p.set_revision(1);
        r.set_revision(2);
    }
    SECTION("previous rejection") {
        p.set_update_rejected("rejected");
    }
    SECTION("missing identity") {
        r.clear_mission_id();
    }
    SECTION("missing step") {
        r.clear_move_node_id();
    }
    SECTION("skipped revision") {
        r.set_revision(2);
    }
    SECTION("no increase") {
        r.set_released_nodes(2);
    }
    SECTION("outside route") {
        r.set_released_nodes(6);
    }
    SECTION("tail replacement") {
        r.mutable_replace_tail();
    }
    SECTION("missing released nodes") {
        r.clear_released_nodes();
    }
    SECTION("invalid previous base") {
        p.set_released_nodes(0);
    }
    SECTION("revision overflow") {
        p.set_revision(
            std::numeric_limits<std::uint32_t>::max());
        p.set_confirmed_revision(p.revision());
        r.set_revision(0);
    }

    CHECK_THROWS_AS(
        ExtensionCommand(r, p),
        std::invalid_argument);
}

TEST_CASE("extension: tail update follows the new geometry", "[extension-command]") {
    auto saved = request();
    auto at_boundary = progress();
    at_boundary.set_last_node_index(1);
    at_boundary.set_waiting_for_release(true);
    auto* tail = saved.mutable_replace_tail();
    tail->set_from_index(1);
    tail->add_nodes()->set_node_id("D");
    tail->add_nodes()->set_node_id("C");
    tail->add_edges()->set_edge_id("BD");
    tail->add_edges()->set_edge_id("DC");

    std::uint32_t released = 4;
    SECTION("a tail-only change keeps the existing grant") {
        saved.clear_released_nodes();
        released = 2;
    }
    SECTION("the robot has not reached the last issued node") {
        at_boundary.set_last_node_index(0);
        CHECK_THROWS_AS(ExtensionCommand(saved, at_boundary), std::invalid_argument);
        return;
    }
    SECTION("an update cannot remove an issued node") {
        tail->set_from_index(0);
        CHECK_THROWS_AS(ExtensionCommand(saved, at_boundary), std::invalid_argument);
        return;
    }

    ExtensionCommand cmd(saved, at_boundary);
    cmd.observe(at_boundary);
    CHECK(cmd.state() == ExtensionCommand::State::DispatchPending);
    CHECK(cmd.request().SerializeAsString() == saved.SerializeAsString());
    auto next = progress(1, 0, released);
    next.set_total_nodes(4); // Точка стыка остаётся под индексом 1, за ней два узла.
    cmd.observe(next);
    CHECK(cmd.state() == ExtensionCommand::State::RobotPending);
    next.set_confirmed_revision(1);
    cmd.observe(next);
    CHECK(cmd.state() == ExtensionCommand::State::Confirmed);
}

TEST_CASE("A detour becomes the displayed route after robot confirmation", "[solo-detour]") {
    auto saved = request();
    auto previous = progress();
    previous.set_last_node_index(1);
    previous.set_waiting_for_release(true);
    auto* tail = saved.mutable_replace_tail();
    tail->set_from_index(1);
    tail->add_nodes()->set_node_id("D");
    tail->add_nodes()->set_node_id("C");
    tail->add_edges()->set_edge_id("BD");
    tail->add_edges()->set_edge_id("DC");
    ExtensionCommand command(saved, previous);

    std::vector<std::string> nodes{"A", "B", "X", "Y", "C"};
    std::vector<std::string> edges{"AB", "BX", "XY", "YC"};
    auto applied = progress(1, 0, 4);
    applied.set_total_nodes(4);
    applied.set_last_node_index(1);
    applied.set_last_node_id("B");
    command.observe(applied);
    CHECK_FALSE(command.install_tail(applied, nodes, edges));
    CHECK(nodes == std::vector<std::string>{"A", "B", "X", "Y", "C"});

    // Ответ RPC может подтвердить команду раньше, чем старый статус дойдёт по стриму.
    auto confirmed = applied;
    confirmed.set_confirmed_revision(1);
    command.observe(confirmed);
    CHECK_FALSE(command.install_tail(applied, nodes, edges));

    confirmed.set_last_node_index(2);
    confirmed.set_last_node_id("D");
    REQUIRE(command.install_tail(confirmed, nodes, edges));
    CHECK(nodes == std::vector<std::string>{"A", "B", "D", "C"});
    CHECK(edges == std::vector<std::string>{"AB", "BD", "DC"});
}
