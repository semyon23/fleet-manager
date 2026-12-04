"""Choose who crosses first using two real orders and confirmed robot state."""

import os
from contextlib import ExitStack

import pytest

from test_deadlock_stand import released
from test_move_restart_stand import wait
from test_multi_release_forecast_stand import add_free_robot
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("INTERSECTION_ORDER_STAND") != "1",
                                reason="isolated crossing order stand")
FAR, NEAR = "crossing-far", "crossing-near"


def layout():
    # У D есть 17 м уже выданного подъезда S–C. A должен проехать 25 м до X.
    points = {"S": (1, 8), "C": (18, 8), "X": (22, 8), "Y": (27, 8),
              "A": (22, 33), "Z": (22, 3), "H": (18, 12), "E": (30, 8)}
    roads = ("SC", "CX", "XY", "AX", "XZ", "CH", "YE")
    return dict(id="map_1", name="Intersection order", width=660, height=700,
                meta={"resolution": .05, "origin": [0, 0, 0]},
                waypoints=[dict(id=node, u=round(x / .05), v=700 - round(y / .05))
                           for node, (x, y) in points.items()],
                edges=[dict(id=edge, **{"from": edge[0], "to": edge[1]})
                       for road in roads for edge in (road, road[::-1])],
                stations=[], zones=[], assignedRobots=[])


def crossing_grant(events, mission):
    return next((index + 1 for index, (kind, msg) in enumerate(events)
                 if kind == "order" and msg["orderId"] == mission + "-s0" and "X" in released(msg)), None)


@pytest.mark.parametrize("blocked", [False, True], ids=["near-robot-first", "exit-occupied"])
def test_intersection_order(blocked, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(lead_start="A", peer_start="S", layout=layout())
        add_free_robot(stand)
        if blocked:
            stand.place("E", "Y")

        stand.trip(NEAR, "D", "Y")
        stand.state("D", NEAR, lambda state: state["orderUpdateId"] == 1 and state["driving"]
                    and state["lastNodeId"] == "S" and 7.5 < state["mobileRobotPosition"]["x"] < 10.0,
                    "D is moving toward C with the crossing outside its base")
        stand.trip(FAR, "A", "Z")

        winner, loser = (FAR, NEAR) if blocked else (NEAR, FAR)
        wait(lambda: crossing_grant(stand.events(), winner), f"first crossing grant for {winner}", 20)
        if blocked:
            wait(lambda: stand.sealed(FAR), "A completed while the exit for D was occupied", 55)
            stand.place("E", "E")

        wait(lambda: stand.sealed(FAR) and stand.sealed(NEAR), "both original missions completed", 70)
        stand.broker_barrier()
        events = stand.events()
        first = crossing_grant(events, winner)
        second = crossing_grant(events, loser)
        assert first is not None and second is not None
        exit_node = "Z" if blocked else "Y"
        clear = next(index + 1 for index, (kind, msg) in enumerate(events)
                     if kind == "state" and msg["orderId"] == winner + "-s0" and msg["lastNodeId"] == exit_node)
        assert first < clear < second
        if not blocked:
            # Первое разрешение включает и перекрёсток, и его выход.
            assert released(events[first - 1][1])[-2:] == ["X", "Y"]
            assert "[traffic] intersection X: D before A" in (tmp_path / "control.log").read_text()
