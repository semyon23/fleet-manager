"""Verify traffic priority by the order of real MQTT grants."""

import os
import time
from contextlib import ExitStack

import pytest

from test_move_restart_stand import wait
from test_multi_release_forecast_stand import add_free_robot
from test_sipp_detour_stand import SippStand


pytestmark = pytest.mark.skipif(os.getenv("GRANT_PRIORITY_STAND") != "1",
                                reason="isolated three-simulator traffic stand")
LEAD = "priority-lead"
PEER = "priority-peer"
CLEAR = "priority-clear"
POINTS = {"B": (1, 13), "E": (5, 13), "C": (8, 13), "P": (5, 10),
          "S": (5, 1), "Q": (5, 16), "Y": (8, 15)}
ROADS = ("BE", "EC", "SP", "PE", "EQ", "EY")


def create(stand, mid, robot, goals, priority="NORMAL"):
    code, body = stand.http("POST", "/api/fms/missions",
                            dict(id=mid, name=mid, requestedRobotId=robot, mapId="map_1",
                                 priority=priority, steps=[{"nodeId": goal} for goal in goals]))
    assert code == 201, (code, body)


def wait_at(stand, order_id, node):
    stand.wire.state(stand.mark, lambda st: st["orderId"] == order_id
                     and st["lastNodeId"] == node and not st["driving"]
                     and st.get("newBaseRequest"), f"{order_id} waits at {node}")


@pytest.mark.parametrize("mode", ["waited-first", "high-priority", "aged-normal"])
def test_shared_passage_priority(mode, tmp_path):
    with ExitStack() as stack:
        s = SippStand(stack, tmp_path)
        roads = [edge for road in ROADS for edge in (road, road[::-1])]
        s.prepare((POINTS, roads), lead_start="B", peer_start="S")
        add_free_robot(s)  # E стоит на общем узле E.

        if mode == "aged-normal":
            create(s, LEAD, "A", ["C"])
            wait_at(s, LEAD + "-s0", "B")
            time.sleep(31)
            create(s, PEER, "D", ["P", "Q"], "HIGH")
        else:
            create(s, PEER, "D", ["P", "Q"], "HIGH" if mode == "high-priority" else "NORMAL")
            # D начал миссию раньше, но до запроса общего проезда ему ещё надо доехать до P.
            s.state("D", PEER, lambda st: st["driving"], "D drives toward P")
            create(s, LEAD, "A", ["C"])
            wait_at(s, LEAD + "-s0", "B")

        wait_at(s, PEER + "-s1", "P")
        create(s, CLEAR, "E", ["Y"])
        wait(lambda: s.sealed(CLEAR), "third robot left the common node", 30)

        def crossing_grants():
            return [(index, msg["orderId"]) for index, (kind, msg) in enumerate(s.events())
                    if kind == "order" and msg["orderId"] in {LEAD + "-s0", PEER + "-s1"}
                    and any(n["nodeId"] == "E" and n["released"] for n in msg["nodes"])]

        first = PEER + "-s1" if mode == "high-priority" else LEAD + "-s0"
        _, winner = wait(crossing_grants, "first moving grant through E", 30)[0]
        assert winner == first
        wait(lambda: s.sealed(LEAD) and s.sealed(PEER), "both missions completed", 40)
        s.broker_barrier()
        assert [name for _, name in crossing_grants()] == [
            first, LEAD + "-s0" if first == PEER + "-s1" else PEER + "-s1"]
