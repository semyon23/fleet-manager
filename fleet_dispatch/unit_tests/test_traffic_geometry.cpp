#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "../include/RobotStatusBuilder.hpp"

TEST_CASE("The traffic footprint covers the body and declared load offset", "[traffic-geometry]") {
    vda5050::Factsheet factsheet;
    CHECK_FALSE(traffic_body_radius(factsheet));

    factsheet.physical_parameters.length = 0.8;
    factsheet.physical_parameters.width = 0.6;
    REQUIRE(traffic_body_radius(factsheet));
    CHECK(*traffic_body_radius(factsheet) == Catch::Approx(0.5));

    // Полметра до центра груза и ещё полметра до его угла.
    vda5050::LoadSet load;
    load.bounding_box_reference = vda5050::BoundingBoxReference{0.3, 0.4};
    load.load_dimensions = vda5050::LoadDimensions{0.8, 0.6};
    factsheet.load_specification.load_sets = std::vector{load};
    REQUIRE(traffic_body_radius(factsheet));
    CHECK(*traffic_body_radius(factsheet) == Catch::Approx(1.0));

    vda5050::Envelope2d envelope;
    envelope.vertices = {{-1.1, 0}, {0, 0.5}, {0, -0.5}};
    factsheet.mobile_robot_geometry.envelopes2d = std::vector{envelope};
    REQUIRE(traffic_body_radius(factsheet));
    CHECK(*traffic_body_radius(factsheet) == Catch::Approx(1.1));
}

TEST_CASE("State can enlarge the traffic footprint until the load is gone", "[traffic-geometry]") {
    vda5050::State state;
    vda5050::Load load;
    load.bounding_box_reference = vda5050::BoundingBoxReference{0, -0.6};
    load.load_dimensions = vda5050::LoadDimensions{0.8, 0.6};
    state.loads = std::vector{load};
    fms::v1::RobotStatus status;
    status.set_traffic_body_radius(0.5);

    fill_status(state, status);
    CHECK(status.traffic_load_radius() == Catch::Approx(1.1));
    state.loads->clear();
    fill_status(state, status);
    CHECK(status.traffic_load_radius() == 0);
    CHECK(status.traffic_body_radius() == Catch::Approx(0.5));
}
