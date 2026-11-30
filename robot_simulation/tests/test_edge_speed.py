"""Проверка maximumSpeed из MQTT order по скорости в visualization."""

import math

import pytest

from order_builder import Route, build_order, new_order_id


@pytest.mark.parametrize("extend", [False, True], ids=["initial", "extend"])
def test_edge_speed_limit(robot, fms, extend):
    start = robot.pose()
    route = Route(start, count=2, step=4.0)
    order_id = new_order_id()
    fast_limit, slow_limit = 0.8, 0.3

    # Тестовый маршрут может начинаться с любого угла. Меряем метры вдоль него.
    cos_heading, sin_heading = math.cos(start.theta), math.sin(start.theta)

    def progress(message):
        position = message["mobileRobotPosition"]
        return (position["x"] - start.x) * cos_heading + (position["y"] - start.y) * sin_heading

    def speed(message):
        velocity = message["velocity"]
        return math.hypot(velocity.get("vx", 0.0), velocity.get("vy", 0.0))

    order = build_order(order_id, 0, route.nodes, released=2 if extend else 3, map_id=route.map_id)
    order["edges"][0]["maximumSpeed"] = fast_limit
    order["edges"][1]["maximumSpeed"] = slow_limit
    visualizations = fms.mark("visualization")
    robot.wait_accepted(order, robot.send(order))

    if extend:
        # Выдаём продолжение во время движения по A–B, с запасом до стыка.
        fms.wait_message("visualization", lambda m: progress(m) >= 0.7 and speed(m) > 0.6,
                         robot.t(8.0), since=visualizations, what="robot moving on A–B")
        update = build_order(order_id, 1, route.nodes[1:], released=2, map_id=route.map_id, first_seq=2)
        update["edges"][0]["maximumSpeed"] = slow_limit
        robot.wait_accepted(update, robot.send(update))

    final = robot.wait_idle(robot.drive_timeout(8))
    assert final["orderId"] == order_id
    assert final["orderUpdateId"] == int(extend)
    assert final["lastNodeId"] == route.node_id(2)

    samples = [(progress(rec.payload), speed(rec.payload))
               for rec in fms.messages("visualization", since=visualizations)]
    fast = [v for x, v in samples if 0.7 <= x <= 2.0]
    entering = [v for x, v in samples if 3.85 <= x < 4.0]
    slow = [v for x, v in samples if x >= 4.0]
    assert fast and max(fast) > 0.6
    assert all(v <= fast_limit + 1e-6 for _, v in samples), samples
    assert entering and min(entering) > 0.1  # При ранней выдаче у B не нужна полная остановка.
    assert slow
    assert max(entering + slow) <= slow_limit + 1e-6, samples


@pytest.mark.parametrize("limit", [0.0, -0.2])
def test_rejects_non_positive_edge_speed(robot, limit):
    before = robot.state()
    route = Route(robot.pose(), count=1)
    order = build_order(new_order_id(), 0, route.nodes, released=2, map_id=route.map_id)
    order["edges"][0]["maximumSpeed"] = limit

    state = robot.wait_error("VALIDATION_FAILURE", robot.send(order))
    assert state["orderId"] == before["orderId"]
    assert state["lastNodeId"] == before["lastNodeId"]
    assert not state["driving"]
