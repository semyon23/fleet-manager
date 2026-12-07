"""Partial replacement selected by control and observed on the simulator wire."""

import json
import os
from contextlib import ExitStack

import pytest

import fleet_dispatch_pb2 as dp
from test_first_step_route_stand import MID, ORDER_ID, StepStand
from test_move_restart_stand import stop, wait
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("ALTERNATIVE_APPROACH_STAND") != "1",
                                reason="isolated two-simulator traffic stand")
POINTS = {"A": (1, 4), "B": (2, 4), "X": (10, 4), "C": (12, 4),
          "P": (4, 6), "Q": (8, 6), "Y": (10, 8), "H": (8, 8)}
# Боковой карман делает Q выходом из цепочки B–P–Q.
EDGES = ["AB", "BA", "BX", "XB", "XC", "CX", "BP", "PB",
         "PQ", "QP", "QX", "XQ", "XY", "YX", "QH", "HQ"]
PEER = "peer-at-crossing"
DIRECT = ["B", "X", "C"]


def create(stand, mid, robot, steps):
    code, body = stand.http("POST", "/api/fms/missions", dict(
        id=mid, name=mid, requestedRobotId=robot, mapId="map_1", steps=steps))
    assert code == 201, (code, body)


def orders(stand):
    return [order for raw in stand.wire.raw("order", stand.mark)
            if (order := json.loads(raw))["orderId"] == ORDER_ID]


def waiting_at(stand, node, revision):
    return stand.wire.state(
        stand.mark, lambda st: st["orderId"] == ORDER_ID
        and st["orderUpdateId"] == revision and st["lastNodeId"] == node
        and st.get("newBaseRequest") and not st["driving"],
        f"A waits at {node} on revision {revision}")


def finish(stand, revision):
    stand.wire.state(stand.mark, lambda st: st["orderId"] == ORDER_ID
                     and st["orderUpdateId"] == revision and st["lastNodeId"] == "C"
                     and not st["driving"] and not st["nodeStates"] and not st["edgeStates"],
                     "A reaches the original goal C")
    wait(lambda: stand.sealed(MID), "original mission completed", 25)


@pytest.mark.parametrize("case", ["normal", "recheck", "restart"])
def test_alternative_approach(case, tmp_path):
    with ExitStack() as stack:
        s = StepStand(stack, tmp_path) if case == "recheck" else SippStand(stack, tmp_path)
        s.prepare((POINTS, EDGES))
        if case == "recheck":
            s.dbproxy.hold_grant = True
        create(s, MID, "A", [{"nodeId": "B"}, {"nodeId": "C"}])

        if case == "recheck":
            assert s.dbproxy.grant_committed.wait(20), "the partial grant was not journaled"
            (saved,) = s.step_grants()
            request = dp.ExtendMissionRequest.FromString(saved.command.request_proto)
            assert request.HasField("replace_tail") and request.released_nodes == 2
            # Между записью и отправкой сосед занимает последнюю точку резерва.
            s.place("D", "P")
            sent, looked_up = s.fdproxy.count("ExtendMission"), s.fdproxy.count("GetMission")
            s.dbproxy.release_grant.set()
            wait(lambda: s.fdproxy.count("GetMission") >= looked_up + 2,
                 "control rechecked the journaled grant", 10)
            s.broker_barrier()
            assert s.fdproxy.count("ExtendMission") == sent
            assert [o["orderUpdateId"] for o in orders(s)] == [0]
            s.place("D", "X")

        waiting_at(s, "Q", 2)
        assert s.status("D").last_node_id == "X"
        initial, partial, to_q = orders(s)
        assert [node["nodeId"] for node in initial["nodes"]] == DIRECT
        assert [(node["nodeId"], node["released"]) for node in partial["nodes"]] == [
            ("B", True), ("P", True), ("Q", False), ("X", False), ("C", False)]
        assert [(edge["edgeId"], edge["released"]) for edge in partial["edges"]] == [
            ("BP", True), ("PQ", False), ("QX", False), ("XC", False)]
        assert [n["nodeId"] for n in to_q["nodes"] if n["released"]] == ["P", "Q"]
        assert partial["nodes"][0] == initial["nodes"][0]

        if case == "restart":
            stop(s.ctl, abrupt=True)
            s.control()
            wait(lambda: s.remaining(MID, "mission_stream") == ["Q"],
                 "control recovered the issued prefix ending at Q", 30)
            assert [o["orderUpdateId"] for o in orders(s)] == [0, 1, 2]

        s.trip(PEER, "D", "Y")
        wait(lambda: s.sealed(PEER), "control confirms D's completion after it leaves X", 25)
        finish(s, 3)
        events = s.events()
        clear = next(i for i, (kind, st) in enumerate(events) if kind == "state"
                     and st["orderId"] == PEER + "-s0" and st["lastNodeId"] == "Y"
                     and not st["driving"])
        continued = next(i for i, (kind, order) in enumerate(events) if kind == "order"
                         and order["orderId"] == ORDER_ID and order["orderUpdateId"] == 3)
        assert clear < continued
        updates = orders(s)
        assert [o["orderUpdateId"] for o in updates] == [0, 1, 2, 3]
        assert [n["nodeId"] for n in updates[-1]["nodes"] if n["released"]] == ["Q", "X", "C"]
        if case == "recheck":
            assert s.step_grants()[0].command.request_proto == saved.command.request_proto


def test_alternative_approach_keeps_neighbors_exit_free(tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path)
        s.prepare((POINTS, EDGES))
        # Пока D выполняет действие в X, выезд X-Q-P есть в следующем шаге.
        # P и Q пока свободны, но стоянка A на них помешает D уйти из X.
        action = {"actionType": "simulatedAction",
                  "actionParameters": [{"key": "duration", "value": 15}]}
        create(s, PEER, "D", [{"nodeId": "X", "actions": [action]}, {"nodeId": "P"}])
        s.state("D", PEER, lambda st: any(a["actionStatus"] == "RUNNING"
                                         for a in st["actionStates"]),
                "D is busy with its action at X")
        create(s, MID, "A", [{"nodeId": "B"}, {"nodeId": "C"}])
        waiting_at(s, "B", 0)
        s.broker_barrier()
        assert [o["orderUpdateId"] for o in orders(s)] == [0]

        finish(s, 1)
        wait(lambda: s.sealed(PEER), "D completed its exit through Q and P", 25)
        initial, direct = orders(s)
        assert initial["orderUpdateId"] == 0 and direct["orderUpdateId"] == 1
        assert [n["nodeId"] for n in direct["nodes"] if n["released"]] == DIRECT
