"""Reproduce the first traffic choice after a robot reports a transit node."""

import json
import os
import signal
from contextlib import ExitStack

import pytest

from test_move_restart_stand import wait
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("TRANSIT_RELEASE_STAND") != "1",
                                reason="isolated two-simulator traffic stand")
LEAD = "transit-lead"
PEER = "transit-peer"
POINTS = {"B": (2, 4), "X": (4, 4), "C": (8, 4),
          "P": (4, 1), "Y": (4, 8), "W": (4, 11)}
EDGES = ["BX", "XB", "XC", "CX", "PX", "XP", "XY", "YX", "BW", "WB", "WC", "CW"]


def before_crossing(state):
    pose = state["mobileRobotPosition"]
    return (state["orderUpdateId"] == 1 and state["lastNodeId"] == "X"
            and state["driving"] and 3.5 <= pose["y"] < 4.)


def wait_at_transition(stand):
    stand.trip(PEER, "D", "Y")
    stand.state("D", PEER, before_crossing, "D has reported X while still approaching its centre")
    # Сохраняем первый кадр с X до выбора FMS. Следующий кадр уже может
    # показать D внутри XY и скрыть исходную ошибку прогноза.
    os.killpg(stand.peer.pid, signal.SIGSTOP)
    try:
        wait(lambda: stand.remaining(PEER, "mission_stream") == ["X", "Y"],
             "control sees the confirmed route X-Y", 1.5)
        peer = stand.status("D")
        assert peer.last_node_id == "X" and peer.driving and 3.5 <= peer.pose.y < 4.
        stand.trip(LEAD, "A", "C")

        def chosen():
            orders = [json.loads(raw) for raw in stand.orders("A", LEAD)]
            assert all(order["orderUpdateId"] == 0 for order in orders), orders
            return any(f"mission {LEAD}:" in line and "SIPP waits for confirmed release" in line
                       for line in (stand.tmp / "control.log").read_text().splitlines())

        wait(chosen, "FMS chooses the short path with waiting", 2)
    finally:
        os.killpg(stand.peer.pid, signal.SIGCONT)


@pytest.mark.parametrize("peer_moving", [True, False], ids=["transit", "parked"])
def test_transit_release(peer_moving, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare((POINTS, EDGES), peer_start="P" if peer_moving else "X", lead_start="B")
        if peer_moving:
            wait_at_transition(stand)
        else:
            stand.trip(LEAD, "A", "C")

        stand.arrived("A", LEAD, "C")
        wait(lambda: stand.sealed(LEAD), "lead mission completed", 25)
        orders = [json.loads(raw) for raw in stand.orders("A", LEAD)]
        assert [order["orderUpdateId"] for order in orders] == [0, 1]
        assert [node["nodeId"] for node in orders[0]["nodes"]] == ["B", "X", "C"]
        expected = ["B", "X", "C"] if peer_moving else ["B", "W", "C"]
        assert [node["nodeId"] for node in orders[1]["nodes"] if node["released"]] == expected

        if peer_moving:
            events = stand.events()
            released = next(i for i, (kind, data) in enumerate(events)
                            if kind == "state" and data["orderId"] == PEER + "-s0"
                            and data["lastNodeId"] == "Y")
            granted = next(i for i, (kind, data) in enumerate(events)
                           if kind == "order" and data == orders[1])
            assert released < granted
        else:
            assert stand.status("D").last_node_id == "X"
