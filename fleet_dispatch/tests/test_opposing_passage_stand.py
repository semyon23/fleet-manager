"""Verify ordering and clearance of a shared section using real MQTT grants."""

import os
from contextlib import ExitStack

import pytest

from test_intersection_order_stand import crossing_grant, map_layout
from test_move_restart_stand import wait
from test_multi_release_forecast_stand import add_free_robot
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("OPPOSING_PASSAGE_STAND") != "1",
                                reason="isolated opposing passage stand")
FAR, NEAR, THIRD = "opposing-far", "opposing-near", "opposing-third"


def layout(*, long_exit=False):
    y = 45 if long_exit else 12
    points = {"A": (1, y), "L": (26, y), "M": (29, y), "R": (32, y),
              "Z": (36, y), "S": (32, y + 20), "C": (32, y + 7),
              "H": (37, y + 8), "Y": (26, 5 if long_exit else 7),
              "E": (37, y + 5), "W": (26, y + 5)}
    return map_layout(points, ("AL", "LM", "MR", "RZ", "SC", "CR", "CH", "LY", "RE", "LW"),
                      800, 1340 if long_exit else 700)


def add_third(stand):
    add_free_robot(stand)
    stand.wire.sub.clear()
    rc, _ = stand.wire.client.subscribe("amr/v3/ktc/amr103/#", qos=1)
    assert rc == 0 and stand.wire.sub.wait(5)


def enter(events, mission, step="s0"):
    # Считаем уже разрешение на вход. Остановка у L или R после въезда
    # тоже заняла бы общий участок.
    return crossing_grant(events, mission, "L" if mission == FAR else "R", step=step)


def at_exit(events, mission, node, step="s0"):
    return next(i + 1 for i, (kind, msg) in enumerate(events)
                if kind == "state" and msg["orderId"] == f"{mission}-{step}" and msg["lastNodeId"] == node)


@pytest.mark.parametrize("blocked", [False, True], ids=["clear-exit", "occupied-exit"])
def test_opposing_passage_with_next_step(blocked, tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(lead_start="A", peer_start="S", layout=layout())
        add_third(stand)
        if blocked:
            stand.place("E", "Y")

        # У D уже выдан подъезд S–C. Сам встречный участок относится к его
        # следующему шагу, который ещё не опубликован даже как horizon.
        code, result = stand.http("POST", "/api/fms/missions",
                                  dict(id=NEAR, name=NEAR, requestedRobotId="D", mapId="map_1",
                                       steps=[{"nodeId": "C"}, {"nodeId": "Y"}]))
        assert code == 201, result
        stand.state("D", NEAR, lambda state: state["orderUpdateId"] == 1 and state["driving"]
                    and state["lastNodeId"] == "S" and 23 < state["mobileRobotPosition"]["y"] < 26,
                    "D is on its confirmed first step toward C")
        stand.trip(FAR, "A", "Z")

        def first_through():
            events = stand.events()
            return min(((i, mid) for mid, step in ((FAR, "s0"), (NEAR, "s1"))
                        if (i := enter(events, mid, step)) is not None), default=None)

        first, winner = wait(first_through, "first opposing passage grant", 30)
        assert winner == (FAR if blocked else NEAR)
        events = stand.events()
        far_start = next(i + 1 for i, (kind, msg) in enumerate(events) if kind == "order"
                         and msg["orderId"] == f"{FAR}-s0" and msg["orderUpdateId"] == 0)
        near_next_step = next((i + 1 for i, (kind, msg) in enumerate(events) if kind == "order"
                               and msg["orderId"] == f"{NEAR}-s1" and msg["orderUpdateId"] == 0), None)
        first_released = [n["nodeId"] for n in events[first - 1][1]["nodes"] if n["released"]]
        if blocked:
            assert first_released[-4:] == ["L", "M", "R", "Z"]
            wait(lambda: stand.sealed(FAR), "A cleared the section with Y occupied", 60)
            assert enter(stand.events(), NEAR, "s1") is None
            stand.place("E", "E")
        else:
            assert near_next_step is not None and far_start < near_next_step < first
            assert first_released[-4:] == ["R", "M", "L", "Y"]

        wait(lambda: stand.sealed(FAR) and stand.sealed(NEAR), "both missions completed", 100)
        stand.broker_barrier()
        events = stand.events()
        clear = at_exit(events, FAR, "Z") if blocked else at_exit(events, NEAR, "Y", "s1")
        second = enter(events, NEAR, "s1") if blocked else enter(events, FAR)
        assert second is not None and first < clear < second


def test_new_opposing_request_waits_for_the_older_request(tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(lead_start="A", peer_start="C", layout=layout(long_exit=True))
        add_third(stand)

        # Длинный выезд D удерживает L достаточно долго, чтобы ожидание A
        # повысило его ранг до появления новой заявки E.
        stand.trip(NEAR, "D", "Y")
        wait(lambda: crossing_grant(stand.events(), NEAR, "Y"), "D got the long exit", 30)
        stand.trip(FAR, "A", "Z")
        stand.state("A", FAR, lambda state: state.get("newBaseRequest") and not state["driving"],
                    "A is waiting outside the section")
        stand.state("D", NEAR, lambda state: state["lastNodeId"] == "L" and state["driving"]
                    and 7 < state["mobileRobotPosition"]["y"] < 10, "D is about to clear L")
        stand.trip(THIRD, "E", "W")

        wait(lambda: all(stand.sealed(mid) for mid in (FAR, NEAR, THIRD)), "all three missions completed", 135)
        stand.broker_barrier()
        events = stand.events()
        request = next(i + 1 for i, (kind, msg) in enumerate(events) if kind == "order"
                       and msg["orderId"] == f"{THIRD}-s0" and msg["orderUpdateId"] == 0)
        far = enter(events, FAR)
        third = enter(events, THIRD)
        assert far is not None and third is not None
        assert request < at_exit(events, NEAR, "Y") < far < at_exit(events, FAR, "Z") < third
