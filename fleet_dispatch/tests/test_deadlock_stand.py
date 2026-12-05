"""Use the normal mission API, real control/dispatch/database and simulator MQTT."""

import json
import os
from contextlib import ExitStack
from urllib.request import urlopen

import pytest

from test_move_restart_stand import wait
from test_multi_release_forecast_stand import add_free_robot
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("DEADLOCK_STAND") != "1",
                                reason="isolated two-simulator traffic stand")
LEFT, RIGHT = "deadlock-left", "deadlock-right"


def geometry(with_pocket, *, parked_exit=False):
    points = {"L": (2, 4), "J": (5, 4), "R": (8, 4)}
    roads = ["LJ", "JR"]
    if with_pocket:
        points["P"] = (8 if parked_exit else 5, 6)
        roads.append("RP" if parked_exit else "JP")
    return points, [edge for road in roads for edge in (road, road[::-1])]


def create(stand, mid, robot, *goals):
    code, body = stand.http("POST", "/api/fms/missions",
                            dict(id=mid, name=mid, requestedRobotId=robot, mapId="map_1",
                                 steps=[{"nodeId": goal} for goal in goals]))
    assert code == 201, body


def alarms(stand, mid):
    return stand.sql.execute(
        "SELECT alarm_id, active, detail FROM alarms "
        "WHERE mission_id=%s AND code='TRAFFIC_BLOCKED' ORDER BY created_at", (mid,)).fetchall()


def warning(stand, mid, node):
    def active():
        rows = alarms(stand, mid)
        if not rows:
            return None
        assert len(rows) == 1, rows
        alarm_id, active, detail = rows[0]
        assert active and f"at {node}:" in detail, rows
        return alarm_id
    return wait(active, f"one traffic warning for {mid}", 35)


def ui_alarm(stand, alarm_id):
    with urlopen(f"http://{stand.dbhttpaddr}/api/fms/alarms/{alarm_id}", timeout=3) as reply:
        return json.load(reply)


def released(order):
    return [node["nodeId"] for node in order["nodes"] if node["released"]]


def test_passing_pocket(tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(geometry(True), lead_start="L", peer_start="R")
        # First step keeps each robot at its entrance. Both second steps
        # are active and their destinations are held by the other robot.
        create(stand, LEFT, "A", "L", "R")
        create(stand, RIGHT, "D", "R", "L")
        wait(lambda: stand.sealed(LEFT) and stand.sealed(RIGHT),
             "both original missions completed after the maneuver", 65)
        events = stand.events()
        orders = {LEFT + "-s1", RIGHT + "-s1"}
        mover = next(msg["orderId"] for kind, msg in events if kind == "order"
                     and msg["orderId"] in orders and "P" in released(msg))
        peer = (orders - {mover}).pop()
        clear = next(i for i, (kind, msg) in enumerate(events) if kind == "state"
                     and msg["orderId"] == mover and msg["lastNodeId"] == "P")
        grant = next(i for i, (kind, msg) in enumerate(events) if kind == "order"
                     and msg["orderId"] == peer and "J" in released(msg))
        assert clear < grant


def test_opposing_grants_resume_after_the_corridor_clears(tmp_path):
    # The long outside route between L and R passes through both entrances.
    # Both original routes therefore use LX and XR in opposite directions.
    points = {"L": (1, 4), "J": (3, 4), "X": (5, 4), "K": (7, 4),
              "R": (9, 4), "P": (5, 9), "H": (1, 1), "E": (5, 7)}
    roads = ("LJ", "JX", "XK", "KR", "LP", "PR", "LH", "XE")
    edges = [edge for road in roads for edge in (road, road[::-1])]
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare((points, edges), lead_start="L", peer_start="R")
        add_free_robot(stand)
        stand.place("E", "X")
        create(stand, LEFT, "A", "L", "K")
        create(stand, RIGHT, "D", "R", "J", "H")

        for mission, node in ((LEFT, "L"), (RIGHT, "R")):
            state = stand.wire.state(stand.mark, lambda msg: msg["orderId"] == mission + "-s1"
                                     and msg.get("newBaseRequest") and not msg["driving"],
                                     f"{mission} waiting at {node}")
            assert state["lastNodeId"] == node
            assert "X" in {item["nodeId"] for item in state["nodeStates"] if not item["released"]}
        mark = len(stand.events())
        stand.place("E", "E")

        wait(lambda: stand.sealed(LEFT) and stand.sealed(RIGHT),
             "both missions complete after the shared section is clear", 90)
        stand.broker_barrier()
        orders = {LEFT + "-s1", RIGHT + "-s1", RIGHT + "-s2"}
        held, progress = {}, {}
        assert "reserved deadlock maneuver" in (tmp_path / "control.log").read_text()
        for kind, msg in stand.events()[mark:]:
            order = msg["orderId"]
            if order not in orders:
                continue
            if kind == "state":
                progress[order] = msg["lastNodeSequenceId"]
            elif kind == "order":
                held[order] = [edge for edge in msg["edges"] if edge["released"]]
            active = {order_id: {''.join(sorted(edge["edgeId"])) for edge in released_edges
                                 if edge["sequenceId"] > progress.get(order_id, 0)}
                      for order_id, released_edges in held.items()}
            assert active.get(LEFT + "-s1", set()).isdisjoint(
                active.get(RIGHT + "-s1", set()) | active.get(RIGHT + "-s2", set()))


def test_corridor_without_pocket(tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(geometry(False), lead_start="L", peer_start="R")
        create(stand, LEFT, "A", "L", "R")
        create(stand, RIGHT, "D", "R", "L")
        warning(stand, LEFT, "L")
        warning(stand, RIGHT, "R")
        stand.broker_barrier()
        assert not any(kind == "order" and msg["orderId"] in {LEFT + "-s1", RIGHT + "-s1"}
                       and len(released(msg)) > 1 for kind, msg in stand.events())


def test_parked_robot_releases_route_and_clears_the_same_warning(tmp_path):
    with ExitStack() as stack:
        stand = SippStand(stack, tmp_path)
        stand.prepare(geometry(True, parked_exit=True), lead_start="L", peer_start="R")
        create(stand, LEFT, "A", "L", "R")
        alarm_id = warning(stand, LEFT, "L")
        card = ui_alarm(stand, alarm_id)
        assert card["active"] and card["missionId"] == LEFT and card["robotId"] == "A"
        assert card["severity"] == "WARNING" and "robot D" in card["detail"]

        create(stand, RIGHT, "D", "P")
        wait(lambda: stand.sealed(LEFT) and stand.sealed(RIGHT), "both missions completed", 55)
        wait(lambda: alarms(stand, LEFT) and not alarms(stand, LEFT)[0][1],
             "UI alarm was cleared")
        rows = alarms(stand, LEFT)
        assert len(rows) == 1 and rows[0][0] == alarm_id
        assert not ui_alarm(stand, alarm_id)["active"]
