#include "include/motion/RobotDriveController.hpp"

#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <string>
#include <vector>

namespace {
constexpr double tick = 0.1;
constexpr double tolerance = 1e-9;
}

TEST_CASE("simulator: respects the edge limit and the robot limit", "[simulator-edge-speed]") {
    RobotDriveController drive(MotionConfig{});
    DriveWaypoint goal{4.0, 0.0, "B", true, std::nullopt};
    double expected = 1.0;

    SECTION("the edge is slower than the robot") {
        goal.maximum_speed = 0.3;
        expected = 0.3;
    }
    SECTION("the edge is faster than the robot") {
        goal.maximum_speed = 2.0;
    }

    drive.set_path({goal});
    double peak = 0.0;
    for (int i = 0; i < 400 && !drive.path_finished(); ++i) {
        drive.update_position(tick);
        peak = std::max(peak, drive.speed());
    }

    REQUIRE(drive.path_finished());
    CHECK_FALSE(drive.is_moving());
    CHECK(peak <= expected + tolerance);
    CHECK(peak >= expected - 0.01);
}

TEST_CASE("simulator: slows down before entering a slower edge", "[simulator-edge-speed]") {
    RobotDriveController drive(MotionConfig{});
    const DriveWaypoint b{4.0, 0.0, "B", false, std::nullopt, 0.8};
    const DriveWaypoint c{8.0, 0.0, "C", false, std::nullopt, 0.2};
    const DriveWaypoint stitch{4.0, 0.0, "B", false, std::nullopt};
    bool late = false;

    SECTION("both edges were released together") {
        drive.set_path({b, c});
    }
    SECTION("the second edge is released while driving toward B") {
        drive.set_path({b});
        for (int i = 0; i < 80 && drive.x() < 0.8; ++i)
            drive.update_position(tick);
        REQUIRE(drive.speed() > 0.6);
        drive.append_path({stitch, c});
    }
    SECTION("the second edge is released inside the switching radius") {
        drive.set_path({b});
        for (int i = 0; i < 80 && drive.x() < 3.77; ++i)
            drive.update_position(tick);
        REQUIRE(drive.x() >= 3.77);
        REQUIRE(drive.speed() > 0.2);
        drive.append_path({stitch, c});
        late = true;
    }

    std::vector<std::string> reached;
    double speed_at_b = -1.0;
    drive.set_on_node_reached([&](const std::string& node) {
        reached.push_back(node);
        if (node == "B") speed_at_b = drive.speed();
    });

    for (int i = 0; i < 400 && !drive.path_finished(); ++i) {
        drive.update_position(tick);
        // Ограничение A–B должно пережить update. С момента прохождения B действует лимит B–C.
        CHECK(drive.speed() <= (reached.empty() ? 0.8 : 0.2) + tolerance);
    }

    REQUIRE(drive.path_finished());
    REQUIRE(reached == std::vector<std::string>{"B", "C"});
    CHECK_FALSE(drive.is_moving());
    if (late) {
        CHECK(speed_at_b == 0.0);
    } else {
        CHECK(speed_at_b > 0.1);
    }
}

TEST_CASE("simulator: brakes ahead of a short intermediate edge", "[simulator-edge-speed]") {
    RobotDriveController drive(MotionConfig{});
    // На коротком B–C уже поздно начинать торможение перед лимитом C–D.
    drive.set_path({{4.0, 0.0, "B", false, std::nullopt},
                    {4.25, 0.0, "C", false, std::nullopt},
                    {8.0, 0.0, "D", false, std::nullopt, 0.3}});

    double speed_at_c = -1.0;
    drive.set_on_node_reached([&](const std::string& node) {
        if (node == "C") speed_at_c = drive.speed();
    });
    for (int i = 0; i < 400 && !drive.path_finished(); ++i)
        drive.update_position(tick);

    REQUIRE(drive.path_finished());
    CHECK(speed_at_c > 0.1);
    CHECK(speed_at_c <= 0.3 + tolerance);
}
