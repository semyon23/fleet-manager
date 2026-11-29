#include "include/motion/RobotDriveController.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

namespace {
void drive_to_stop(RobotDriveController& drive) {
    // Шаг симулятора 100 мс. Если робот зависнет, тест всё равно закончится.
    for (int tick = 0; tick < 400 && !drive.path_finished(); ++tick)
        drive.update_position(0.1);
}
} // namespace

TEST_CASE("simulator: reaches n024 from the stalled pose", "[simulator-arrival]") {
    const MotionConfig config;
    RobotDriveController drive(config);
    std::vector<std::string> reached;
    drive.set_on_node_reached([&](const std::string& node) { reached.push_back(node); });

    // Поза из лога WSL: до n024 ещё 4,8 см, цель почти сбоку от робота.
    constexpr double x = 43.35758996009827;
    constexpr double y = -4.380829954147345;
    constexpr double theta = -std::numbers::pi / 2.0;
    drive.set_pose(43.34951027276478, -4.333572887797551, -2.9722568772675713);
    drive.set_target(x, y, theta, "n024");
    drive.update_position(0.1);
    REQUIRE(reached.empty());
    REQUIRE(drive.omega() > 0.0);

    drive_to_stop(drive);

    REQUIRE(drive.path_finished());
    REQUIRE(std::hypot(drive.x() - x, drive.y() - y) <= config.lin_tol);
    REQUIRE(std::abs(RobotDriveController::normalize_angle(drive.theta() - theta)) <= config.ang_tol);
    REQUIRE_FALSE(drive.is_moving());
    drive.update_position(0.1);
    REQUIRE(reached == std::vector<std::string>{"n024"});
}

TEST_CASE("simulator: a close target behind the robot still needs approach", "[simulator-arrival]") {
    const MotionConfig config;
    RobotDriveController drive(config);
    std::vector<std::string> reached;
    drive.set_on_node_reached([&](const std::string& node) { reached.push_back(node); });

    // Цель сзади в 4 см. Это вне допуска, хотя старая проверка считала её пройденной.
    drive.set_pose(0.0, 0.0, 0.0);
    drive.set_target(-0.04, 0.0, std::nullopt, "goal");
    drive.update_position(0.1);
    REQUIRE(reached.empty());

    drive_to_stop(drive);

    REQUIRE(drive.path_finished());
    REQUIRE(std::hypot(drive.x() + 0.04, drive.y()) <= config.lin_tol);
    REQUIRE_FALSE(drive.is_moving());
    REQUIRE(reached == std::vector<std::string>{"goal"});
}
