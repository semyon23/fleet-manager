#include "../include/OrderTracker.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("a base request belongs to the confirmed order update", "[base-request]") {
    vda5050::Order order;
    order.order_id = "trip-s0";
    order.order_update_id = 2;
    order.nodes = {{.node_id = "A", .sequence_id = 0, .released = true},
                   {.node_id = "B", .sequence_id = 2, .released = true},
                   {.node_id = "C", .sequence_id = 4}};
    OrderTracker tracker(order, OrderTracker::Clock::now());

    vda5050::State state;
    state.order_id = order.order_id;
    state.last_node_id = "A";
    state.driving = true;
    state.node_states = {{.node_id = "B", .sequence_id = 2, .released = true},
                         {.node_id = "C", .sequence_id = 4}};
    state.new_base_request = true;

    // Устаревший кадр от того же заказа не открывает выдачу на ходу.
    state.order_update_id = 1;
    tracker.on_state(state);
    CHECK_FALSE(tracker.base_requested());

    state.order_update_id = 2;
    tracker.on_state(state);
    CHECK(tracker.base_requested());
    CHECK_FALSE(tracker.waiting_for_release());

    // После отправки следующего update прежний запрос уже использован.
    tracker.update_sent(3, 3);
    CHECK_FALSE(tracker.base_requested());
    tracker.on_state(state);
    CHECK_FALSE(tracker.base_requested());

    state.order_update_id = 3;
    tracker.on_state(state);
    CHECK(tracker.base_requested());

    // Без опционального флага остановка на конце base видна по обычному state.
    state.new_base_request.reset();
    state.last_node_id = "B";
    state.last_node_sequence_id = 2;
    state.node_states.erase(state.node_states.begin());
    state.driving = false;
    tracker.on_state(state);
    CHECK_FALSE(tracker.base_requested());
    CHECK(tracker.waiting_for_release());
}
