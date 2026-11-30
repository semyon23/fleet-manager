#include "include/vda/OrderManager.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("simulator: rejects a released node behind a closed edge", "[simulator-order-release]") {
    vda5050::State state;
    state.operating_mode = vda5050::OperatingMode::Automatic;
    state.mobile_robot_position = vda5050::MobileRobotPosition{
        .map_id = "map_1", .localized = true
    };
    vda5050::Order accepted;
    OrderManager manager(state, accepted);

    vda5050::Order incoming;
    incoming.header.timestamp = vda5050::make_timestamp();
    incoming.header.manufacturer = "ktc";
    incoming.header.serial_number = "amr901";
    incoming.order_id = "a-to-b";
    incoming.nodes = {
        {.node_id = "A", .sequence_id = 0, .released = true,
         .node_position = vda5050::NodePosition{.map_id = "map_1"}},
        {.node_id = "B", .sequence_id = 2, .released = true,
         .node_position = vda5050::NodePosition{.x = 1.0, .map_id = "map_1"}},
    };
    incoming.edges = {{.edge_id = "A-B", .sequence_id = 1, .released = false}};

    SECTION("a new order with the inconsistent flags is rejected") {
        manager.update(vda5050::json(incoming).dump());
        CHECK(state.order_id.empty());
        CHECK(state.node_states.empty());
    }

    SECTION("a rejected update leaves the original horizon in place") {
        // Корректный заказ разрешает только A. Ребро A–B и узел B пока в horizon.
        incoming.nodes.back().released = false;
        manager.update(vda5050::json(incoming).dump());
        REQUIRE(state.order_id == incoming.order_id);
        REQUIRE(state.errors.empty());

        incoming.order_update_id = 1;
        incoming.nodes.back().released = true;
        manager.update(vda5050::json(incoming).dump());
        CHECK(state.order_update_id == 0);
        REQUIRE(state.node_states.size() == 1);
        CHECK(state.node_states.front().node_id == "B");
        CHECK_FALSE(state.node_states.front().released);
    }

    REQUIRE(state.errors.size() == 1);
    CHECK(state.errors.front().error_type == vda5050::error_type::kValidationFailure);
    CHECK(state.errors.front().error_level == vda5050::ErrorLevel::Warning);

    // После исправления флагов тот же заказ или update принимается.
    incoming.edges.front().released = true;
    manager.update(vda5050::json(incoming).dump());
    CHECK(state.order_id == incoming.order_id);
    CHECK(state.order_update_id == incoming.order_update_id);
    CHECK(state.errors.empty());
    REQUIRE(state.node_states.size() == 1);
    CHECK(state.node_states.front().released);
}
