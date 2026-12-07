"""Verify an occupied exit and opposing movement through real MQTT orders."""

import os
from contextlib import ExitStack

import pytest

from test_intersection_order_stand import crossing_grant, map_layout
from test_move_restart_stand import wait
from test_multi_release_forecast_stand import add_free_robot
from test_rolling_grant_stand import released, updates
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("CORRIDOR_EXIT_STAND") != "1",
                                reason="isolated simulator corridor stand")
LEAD = "corridor-lead"
PEER = "corridor-peer"
SIDE = "corridor-side"
POINTS = {"S": (1, 5), "A": (2, 5), "B": (8, 5), "C": (14, 5), "D": (21, 5),
          "G": (23, 5), "Y": (21, 8), "E": (2, 7), "F": (4, 7)}
ROADS = ("SA", "AB", "BC", "CD", "DG", "DY", "AE", "EF")


def layout():
    return dict(id="map_1", name="Corridor exit", width=500, height=240,
                meta={"resolution": .05, "origin": [0, 0, 0]},
                waypoints=[dict(id=node, u=round(x / .05), v=240 - round(y / .05))
                           for node, (x, y) in POINTS.items()],
                edges=[{"id": e, "from": e[0], "to": e[1]}
                       for road in ROADS for e in (road, road[::-1])],
                stations=[], zones=[], assignedRobots=[])


def at_waiting_node(s, robot, mid, node):
    s.state(robot, mid, lambda st: st["lastNodeId"] == node
            and not st["driving"] and st.get("newBaseRequest"),
            f"{robot} waits at {node}")


def finish(s, robot, mid, node):
    s.state(robot, mid, lambda st: st["lastNodeId"] == node and not st["driving"]
            and not st["nodeStates"] and not st["edgeStates"],
            f"{robot} completes {mid} at {node}")
    wait(lambda: s.sealed(mid), f"control closes {mid}", 25)


def corridor_grant(s, mid, interior, path):
    issue, order = wait(lambda: next(((i, order) for i, order in updates(s, mid)
                                    if interior in released(order)), None),
                        f"corridor grant for {mid}", 40)
    assert released(order) == path
    return issue


def test_occupied_exit_and_independent_branch(tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path)
        s.prepare(lead_start="S", peer_start="D", layout=layout())
        add_free_robot(s)
        s.trip(LEAD, "A", "G")
        at_waiting_node(s, "A", LEAD, "A")

        # Пока D держит выход, E выполняет задание на другой ветке.
        s.trip(SIDE, "E", "F")
        wait(lambda: s.sealed(SIDE), "E completes the independent mission", 25)
        assert s.status("E").last_node_id == "F"
        assert s.status("D").last_node_id == "D"
        s.broker_barrier()
        assert [released(order) for _, order in updates(s, LEAD)] == [["S", "A"]]

        s.trip(PEER, "D", "Y")
        # Подъезд до C возможен, когда сосед уже подтвердил выезд.
        # Разрешение на занятый D всё равно ждёт прибытия соседа в Y.
        granted = wait(lambda: crossing_grant(s.events(), LEAD, "D"), "lead can enter D", 40)
        clear = next(i + 1 for i, (kind, msg) in enumerate(s.events()) if kind == "state"
                     and msg["orderId"] == PEER + "-s0" and msg["lastNodeId"] == "Y"
                     and not msg["driving"])
        assert clear < granted
        finish(s, "A", LEAD, "G")


def test_opposing_grants_are_separated(tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path)
        s.prepare(lead_start="A", peer_start="Y", layout=layout())
        s.trip(LEAD, "A", "G")
        corridor_grant(s, LEAD, "B", ["A", "B", "C"])
        # Встречная заявка поступает, когда первый робот уже получил сам выезд D.
        wait(lambda: crossing_grant(s.events(), LEAD, "D"), "D is reserved before the opposing request")

        s.trip(PEER, "D", "E")
        at_waiting_node(s, "D", PEER, "Y")
        s.broker_barrier()
        assert not updates(s, PEER)

        # D получает встречный коридор только после сообщения о выходе A в G.
        granted = corridor_grant(s, PEER, "C", ["D", "C", "B", "A"])
        clear = next(i for i, (kind, msg) in enumerate(s.events()) if kind == "state"
                     and msg["orderId"] == LEAD + "-s0" and msg["lastNodeId"] == "G")
        assert clear < granted
        finish(s, "D", PEER, "E")


@pytest.mark.parametrize("mode", ["side-exit", "opposing-exit", "one-interior", "later-parking"])
def test_corridor_approach_uses_confirmed_exit(mode, tmp_path):
    points = {"S": (1, 8), "A": (3, 8), "B": (5, 8), "C": (8, 8),
              "X": (10, 8), "G": (13, 8), "P": (10, 3), "Y": (10, 13),
              "H": (3, 10), "E": (13, 11)}
    roads = ("SA", "CX", "XG", "PX", "XY", "XE")
    if mode == "one-interior":
        # A уже находится на двусторонней ветке S–A–C–X, как n030 перед n029.
        del points["B"]
        del points["H"]
        roads += ("AC",)
    else:
        roads += ("AB", "BC", "AH")

    with ExitStack() as stack:
        s = SippStand(stack, tmp_path)
        lead_start = "A" if mode == "one-interior" else "S"
        s.prepare(lead_start=lead_start, peer_start="P", layout=map_layout(points, roads, 300, 300))
        parking = "park-at-crossing"
        if mode == "later-parking":
            add_free_robot(s)
            s.wire.sub.clear()
            rc, _ = s.wire.client.subscribe("amr/v3/ktc/amr103/#", qos=1)
            assert rc == 0 and s.wire.sub.wait(5)

        # P–X–Y выезжает поперёк подхода. P–X–C–B–A–H использует сам подход.
        opposing = mode == "opposing-exit"
        exit_node = "H" if opposing else "Y"
        s.trip(PEER, "D", exit_node)
        s.state("D", PEER, lambda st: st["orderUpdateId"] == 1 and st["driving"]
                and st["lastNodeId"] == "P", "owner driving along the confirmed route")
        wait(lambda: crossing_grant(s.events(), PEER, exit_node), "owner has a grant through its exit")
        s.trip(LEAD, "A", "G")

        if opposing:
            at_waiting_node(s, "A", LEAD, "S")
        else:
            wait(lambda: crossing_grant(s.events(), LEAD, "C"), "lead receives the approach to C")

        if mode == "later-parking":
            # Заявка с высоким приоритетом приходит, когда подъезд уже выдан.
            # Парковка на X перекрыла бы единственный выход из C к G.
            code, result = s.http("POST", "/api/fms/missions",
                                  dict(id=parking, name=parking, requestedRobotId="E", mapId="map_1",
                                       priority="HIGH", steps=[{"nodeId": "X"}]))
            assert code == 201, result
            wait(lambda: s.sealed(parking), "parking mission finishes after the lead clears X", 60)

        wait(lambda: s.sealed(LEAD) and s.sealed(PEER), "both moving missions finish", 65)
        s.broker_barrier()
        events = s.events()
        inside = crossing_grant(events, LEAD, "C")
        through = crossing_grant(events, LEAD, "X")
        owner_clear = next(i + 1 for i, (kind, msg) in enumerate(events)
                           if kind == "state" and msg["orderId"] == f"{PEER}-s0"
                           and msg["lastNodeId"] == exit_node and not msg["driving"])
        assert inside is not None and through is not None and owner_clear < through
        if opposing:
            assert owner_clear < inside
        else:
            assert inside < owner_clear
            assert released(events[inside - 1][1])[-1] == "C"

        if mode == "later-parking":
            parking_request = next(i + 1 for i, (kind, msg) in enumerate(events)
                                   if kind == "order" and msg["orderId"] == f"{parking}-s0"
                                   and msg["orderUpdateId"] == 0)
            passed = next(i + 1 for i, (kind, msg) in enumerate(events)
                          if kind == "state" and msg["orderId"] == f"{LEAD}-s0" and msg["lastNodeId"] == "G")
            parking_grant = crossing_grant(events, parking, "X")
            assert parking_grant is not None and parking_request < owner_clear < passed < parking_grant
