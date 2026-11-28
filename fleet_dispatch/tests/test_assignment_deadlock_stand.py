"""A mission that would trap two robots is rerouted before AddMission."""

import json
import os
import time
from contextlib import ExitStack

import pytest

import fleet_database_pb2 as db
from test_independent_motion_stand import MotionStand
from test_move_restart_stand import wait


pytestmark = pytest.mark.skipif(os.getenv("ASSIGNMENT_DEADLOCK_STAND") != "1",
                                reason="private WSL assignment stand")
WAITING = "waiting-for-b"
INCOMING = "vacate-b"


def add_detour(s):
    saved = s.storage.GetMap(db.GetMapRequest(map_id="map_1"), timeout=3).map
    layout = json.loads(saved.body_json)
    # B–H–F avoids C. The extra routing cost keeps B–C–E–M–F the
    # preferred route on an empty map, without slowing the simulator.
    layout["waypoints"].append({"id": "H", "u": 440, "v": 170})
    for src, dst in (("B", "H"), ("H", "B"), ("H", "F"), ("F", "H")):
        layout["edges"].append({"id": src + dst, "from": src, "to": dst, "cost": 45})
    update = {"version": saved.version, "waypoints": layout["waypoints"], "edges": layout["edges"]}

    def update_when_ready():
        code, reply = s.http("PATCH", "/api/fms/maps/map_1?force=true", update)
        if code == 409 and reply.get("code") == "TRAFFIC_ACTIVE":
            return False
        assert code == 200, (code, reply)
        return reply

    wait(update_when_ready, "map updated with a detour", 12)


@pytest.mark.parametrize("detour", [True, False], ids=["detour", "no-detour"])
def test_assignment_deadlock(detour, tmp_path):
    with ExitStack() as stack:
        s = MotionStand(stack, tmp_path)
        s.prepare(crossing=True)
        if detour:
            add_detour(s)

        s.trip(WAITING, "D", "B")
        s.state("D", WAITING, lambda st:
                st["orderUpdateId"] == 1 and st["lastNodeId"] == "C" and not st["driving"] and
                st["nodeStates"] and all(not n["released"] for n in st["nodeStates"]),
                "D waits at C for A to leave B")
        wait(lambda: s.remaining(WAITING, "mission_stream") == ["C"],
             "control sees D waiting at C")

        # A is the sole idle robot. No requestedRobotId pins the candidate.
        code, body = s.http("POST", "/api/fms/missions", dict(
            id=INCOMING, name=INCOMING, mapId="map_1", steps=[{"nodeId": "F"}]))
        assert code == 201 and body["state"] == "QUEUED", (code, body)

        if not detour:
            # Cover an ordinary assignment pass and its safety timer.
            until = time.monotonic() + 6
            while time.monotonic() < until:
                doc = s.storage.GetMission(db.GetMissionRequest(mission_id=INCOMING), timeout=3).mission
                assert doc.state == "QUEUED" and not doc.robot_id, doc
                assert not s.orders("A", INCOMING)
                time.sleep(.25)
            return

        s.arrived("A", INCOMING, "F")
        s.state("D", WAITING, lambda st:
                st["orderUpdateId"] == 2 and st["lastNodeId"] == "B" and not st["driving"] and
                not st["nodeStates"] and not st["edgeStates"], "D finishes its original mission at B")
        wait(lambda: s.sealed(INCOMING) and s.sealed(WAITING), "both missions completed", 35)
        s.broker_barrier()
        # Inspect the actual order sent at assignment, including the unreleased
        # part, and verify it already carries the detour.
        initial, full = map(json.loads, s.orders("A", INCOMING))
        assert [initial["orderUpdateId"], full["orderUpdateId"]] == [0, 1]
        assert [n["nodeId"] for n in initial["nodes"]] == ["B", "H", "F"]
        assert [n["nodeId"] for n in full["nodes"] if n["released"]] == ["B", "H", "F"]
        assert [json.loads(raw)["orderUpdateId"] for raw in s.orders("D", WAITING)] == [0, 1, 2]
