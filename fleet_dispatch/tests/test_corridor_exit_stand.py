"""Verify an occupied exit and opposing movement through real MQTT orders."""

import os
from contextlib import ExitStack

import pytest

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
        granted = corridor_grant(s, LEAD, "B", ["A", "B", "C", "D"])
        clear = next(i for i, (kind, msg) in enumerate(s.events()) if kind == "state"
                     and msg["orderId"] == PEER + "-s0" and msg["lastNodeId"] == "Y"
                     and not msg["driving"])
        assert clear < granted
        finish(s, "A", LEAD, "G")


def test_opposing_grants_are_separated(tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path)
        s.prepare(lead_start="A", peer_start="Y", layout=layout())
        s.trip(LEAD, "A", "G")
        corridor_grant(s, LEAD, "B", ["A", "B", "C", "D"])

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
