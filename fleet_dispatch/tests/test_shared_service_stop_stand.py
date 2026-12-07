"""A temporary visit and final parking use one service pocket in sequence."""

import json
import os
from contextlib import ExitStack
from urllib.request import urlopen

import pytest

from test_intersection_order_stand import map_layout
from test_move_restart_stand import wait
from test_opposing_passage_stand import add_third
from test_parking_exit_stand import ParkingStand, grant


pytestmark = pytest.mark.skipif(os.getenv("SHARED_SERVICE_STAND") != "1",
                                reason="isolated shared service stop stand")

PARK = "service-unload"
VISIT = "service-load"
CLEAR_J = "service-open-entrance"
CLEAR_X = "service-open-exit"


def layout():
    # L и M — места ожидания перед J. Боковая дорога сделала бы их перекрёстками.
    points = {"A": (1, 4), "I": (3, 4), "L": (5, 4),
              "J": (10, 4), "P": (10, 1), "D": (10, 15), "M": (10, 10),
              "X": (15, 4), "Y": (20, 4), "E": (17, 1)}
    return map_layout(points, ("AI", "IL", "LJ", "DM", "MJ",
                                "JP", "JX", "XY", "JE", "XE"), 460, 340)


def task(node, action, pallet):
    return {"nodeId": node, "actions": [{
        "actionType": action, "blockingType": "HARD",
        "actionParameters": [{"key": "loadId", "value": pallet}],
    }]}


def mission(stand, mid, robot, steps, priority="NORMAL"):
    code, body = stand.http("POST", "/api/fms/missions",
                            dict(id=mid, name=mid, requestedRobotId=robot, mapId="map_1",
                                 priority=priority, steps=steps))
    assert code == 201, body


def robot_at(stand, robot, node, *, idle=False):
    # На обычном стенде GET проксирует nginx. Здесь читаем прямо из database.
    with urlopen(f"http://{stand.dbhttpaddr}/api/fms/robots/{robot}", timeout=3) as reply:
        row = json.load(reply)
    status = row.get("status") or {}
    return (status.get("lastNodeId") == node and status.get("connection") == "ONLINE" and
            status.get("driving") is False and
            (not idle or (row.get("availability") or {}).get("state") == "IDLE"))


def waiting_at(stand, mid, step, node):
    stand.wire.state(stand.mark, lambda s: s["orderId"] == f"{mid}-s{step}" and
                     s["lastNodeId"] == node and s.get("newBaseRequest") and not s["driving"],
                     f"{mid} waits at {node}", timeout=35)


def arrival(events, mid, step, node):
    return next(i + 1 for i, (kind, msg) in enumerate(events)
                if kind == "state" and msg["orderId"] == f"{mid}-s{step}" and msg["lastNodeId"] == node)


def check_one_action(events, mid, step, kind):
    oid = f"{mid}-s{step}"
    finished = {a["actionId"] for topic, state in events if topic == "state" and state["orderId"] == oid
                for a in state.get("actionStates", [])
                if a.get("actionType") == kind and a.get("actionStatus") == "FINISHED"}
    assert len(finished) == 1, (oid, kind, finished)


@pytest.mark.parametrize("case", ["clear-exit", "occupied-exit", "after-journal"])
def test_shared_service_stop(case, tmp_path):
    with ExitStack() as stack:
        stand = ParkingStand(stack, tmp_path)
        stand.prepare(lead_start="A", peer_start="D", layout=layout())
        add_third(stand)
        stand.place("E", "J")
        wait(lambda: robot_at(stand, "E", "J", idle=True), "E is stopped at the entrance")

        # A старше и выше по приоритету. В P он закончит миссию и останется.
        mission(stand, PARK, "A", [task("I", "pick", "inbound"), task("P", "drop", "inbound")], "HIGH")
        waiting_at(stand, PARK, 1, "L")
        # D займёт P на время погрузки, затем выедет через J–X к Y.
        mission(stand, VISIT, "D", [task("P", "pick", "outbound"), task("Y", "drop", "outbound")])
        waiting_at(stand, VISIT, 0, "M")

        if case == "after-journal":
            stand.parking_ack.armed = VISIT
            stand.place("E", "E")
            # Путь до P по-прежнему свободен. X занимает выезд во время записи
            # команды в журнал. Нельзя публиковать выдачу по старому снимку.
            try:
                assert stand.parking_ack.committed.wait(12), "the visit grant was not journaled"
                stand.place("E", "X")
                wait(lambda: robot_at(stand, "E", "X"), "E's new position at X is recorded")
                stand.broker_barrier()
                assert grant(stand, VISIT, 0, "P") is None
            finally:
                stand.parking_ack.release.set()
        else:
            stand.trip(CLEAR_J, "E", "X" if case == "occupied-exit" else "E")

        if case != "clear-exit":
            if case == "occupied-exit":
                wait(lambda: stand.sealed(CLEAR_J), "E arrived at X")
            wait(lambda: robot_at(stand, "E", "X", idle=True), "E occupies the exit")
            stand.broker_barrier()
            assert grant(stand, PARK, 1, "P") is None
            assert grant(stand, VISIT, 0, "P") is None
            stand.trip(CLEAR_X, "E", "E")

        wait(lambda: stand.sealed(VISIT) and stand.sealed(PARK), "both deliveries completed", 80)
        stand.broker_barrier()
        events = stand.events()
        first = grant(stand, VISIT, 0, "P")
        second = grant(stand, PARK, 1, "P")
        assert first is not None and second is not None
        clear = arrival(events, CLEAR_J if case == "clear-exit" else CLEAR_X, 0, "E")
        assert clear < first < arrival(events, VISIT, 1, "X") < second
        check_one_action(events, VISIT, 0, "pick")
        check_one_action(events, VISIT, 1, "drop")
        check_one_action(events, PARK, 1, "drop")


def test_new_service_visit_waits_for_the_already_reserved_parking(tmp_path):
    with ExitStack() as stack:
        stand = ParkingStand(stack, tmp_path)
        stand.prepare(lead_start="A", peer_start="D", layout=layout())
        stand.parking_ack.armed = PARK
        stand.parking_ack.whole_step = True
        stand.trip(PARK, "A", "P")

        # A уже получил резерв до P в control. Поздняя заявка D не должна
        # остановить публикацию этого записанного в журнал разрешения.
        try:
            assert stand.parking_ack.committed.wait(10), "terminal grant was not journaled"
            mission(stand, VISIT, "D", [task("P", "pick", "outbound"), task("Y", "drop", "outbound")])
            wait(lambda: grant(stand, VISIT, 0, "D"), "D has its initial order", 8)
            assert grant(stand, PARK, 0, "P") is None
        finally:
            stand.parking_ack.release.set()

        wait(lambda: stand.sealed(PARK), "A published its confirmed grant and parked", 40)
        stand.broker_barrier()
        assert grant(stand, VISIT, 0, "P") is None
        stand.trip(CLEAR_J, "A", "E")
        wait(lambda: stand.sealed(VISIT), "D completed after A left P", 65)
        stand.broker_barrier()
        events = stand.events()
        first = grant(stand, PARK, 0, "P")
        second = grant(stand, VISIT, 0, "P")
        assert first is not None and second is not None
        assert first < arrival(events, CLEAR_J, 0, "E") < second
