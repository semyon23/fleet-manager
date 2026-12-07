"""Verify the first movement of a real control mission on MQTT and in its journal."""

import json
import os
from contextlib import ExitStack

import pytest

import fleet_database_pb2 as db
import fleet_dispatch_pb2 as dp
from test_intersection_order_stand import map_layout
from test_move_restart_stand import wait
from test_shared_service_stop_stand import robot_at
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("FIRST_JUNCTION_BASE_STAND") != "1",
                                reason="isolated first junction base stand")
MID = "first-junction-trip"
POINTS = {"A": (1, 4), "B": (4, 4), "C": (7, 4), "X": (10, 4), "D": (13, 4), "P": (10, 8)}
ROADS = ("AB", "BC", "CX", "XD", "XP")


@pytest.mark.parametrize("start,park,goal,base", [
    pytest.param("A", "P", "D", "ABC", id="clear"),
    pytest.param("A", "C", "D", "AB", id="approach-occupied"),
    pytest.param("A", "X", "D", "ABC", id="junction-occupied"),
    pytest.param("A", "D", "D", "ABC", id="exit-occupied"),
    pytest.param("A", "P", "C", "ABC", id="goal-before-junction"),
    pytest.param("C", "P", "D", "CXD", id="already-at-entrance"),
    pytest.param("A", "B", "D", "ABC", id="no-reachable-stop"),
])
def test_first_junction_base(start, park, goal, base, tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path, max_state_interval_ms=30_000)
        s.prepare(lead_start=start, peer_start=park, layout=map_layout(POINTS, ROADS, 320, 220))
        wait(lambda: robot_at(s, "D", park, idle=True), f"peer is at {park} before assignment")
        s.trip(MID, "A", goal)

        def orders():
            return [json.loads(raw) for raw in s.orders("A", MID)]

        initial = wait(lambda: next(iter(orders()), None), "initial stationary order", 25)
        path = list("ABCXD")
        path = path[path.index(start):path.index(goal) + 1]
        assert initial["orderUpdateId"] == 0
        assert [n["nodeId"] for n in initial["nodes"]] == path
        assert [n["nodeId"] for n in initial["nodes"] if n["released"]] == [start]
        if park == "B":
            # Положительное событие: control действительно проверил закрытое первое ребро.
            wait(lambda: f"mission {MID}: node B is reserved" in (tmp_path / "control.log").read_text(),
                 "first candidate was denied", 20)
            s.broker_barrier()
            assert [o["orderUpdateId"] for o in orders()] == [0]
            s.place("D", "P")

        moving = wait(lambda: next((o for o in orders() if o["orderUpdateId"] > 0), None),
                      "first moving order", 25)
        assert moving["orderUpdateId"] == 1
        assert [(n["nodeId"], n["released"]) for n in moving["nodes"]] == [
            (node, i < len(base)) for i, node in enumerate(path)]
        assert [(e["edgeId"], e["released"]) for e in moving["edges"]] == [
            (a + b, i + 1 < len(base)) for i, (a, b) in enumerate(zip(path, path[1:]))]

        rows = s.storage.ListControlCommands(db.ListControlCommandsRequest(
            mission_id=MID, include_resolved=True), timeout=3).commands
        (saved,) = [row.command for row in rows if row.command.kind == db.CONTROL_COMMAND_KIND_EXTEND_MISSION
                    and row.command.move_node_id == "s0" and row.command.revision == 1]
        assert dp.ExtendMissionRequest.FromString(saved.request_proto).released_nodes == len(base)
        held = json.loads(saved.recovery_json)["protectedBase"]
        assert held["nodes"] == [list(POINTS).index(node) for node in base]
        map_edges = [edge for road in ROADS for edge in (road, road[::-1])]
        assert held["edges"] == [map_edges.index(a + b) for a, b in zip(base, base[1:])]
        if park in {"C", "X"}:
            # Держим соседа на месте до физической остановки A у границы.
            s.state("A", MID, lambda st: st["lastNodeId"] == base[-1] and not st["driving"]
                    and st.get("newBaseRequest"), "A waits before the occupied node")
            s.broker_barrier()
            assert all(n["nodeId"] != park for o in orders() for n in o["nodes"] if n["released"])
        if park in {"C", "X", "D"}:
            s.place("D", "P")
        s.state("A", MID, lambda st: st["lastNodeId"] == goal and not st["driving"]
                and not st["nodeStates"] and not st["edgeStates"], "original mission reaches its goal")
        wait(lambda: s.sealed(MID), "mission sealed", 25)
